# Audio streaming

Opus on the existing LAN routes. PCM stays the default. The phone mic can already ask for
Opus on the way to a remote speaker. The computer-to-phone listen path still asks for PCM.
The tray process that serves the phone was built before this edge, so an Opus body is PCM
until that process is rebuilt.

The live PCM pipe is [android/docs/audio-pipe.md](../../../android/docs/audio-pipe.md).
This file is the codec step. Do not open a WebRTC peer connection for it. WebRTC in this
tree is the audio processor only (`src/audio/audio_apm_host.cpp`,
`src/audio/audio_apm_android.cpp`). Opus sources under `packages/webrtc` are not linked
into this path.

## Wire today

PCM16 is the body when the caller does not ask. A 48 kHz stereo capture is about 192 KB/s,
with no concealment when the link drops.

| Direction | Route | Default | Opus |
|---|---|---|---|
| Computer to phone | `GET /v1/audio/stream` | Chunked `application/octet-stream`, int16. Headers `X-Audio-Sample-Rate`, `X-Audio-Channels`, `X-Audio-Bits`, `X-Audio-Session`, `X-Audio-Codec` | `codec=opus` or `Accept: audio/opus`, plus `bitrate`. The phone asks. A PCM answer is refused |
| Phone to computer | `POST /v1/audio/play` | Raw int16, same rate and channel headers. `play/start` and `play/stop` stay JSON | `Content-Type: audio/opus` from a mic take. Several 20 ms packets in one post. Files and translated speech stay PCM |

`SourceHost` and `SinkHost` stay PCM. Encode and decode sit at the HTTP edge. The monitor,
the recorder, and the speakers never see Opus.

## Codec

- Ask with `codec=opus`, or `Accept: audio/opus` on the stream, or `Content-Type: audio/opus` on play.
- No ask means today's PCM. Current phone builds keep working.
- One 20 ms packet at a time. Two-byte little-endian length, then the packet, on the same chunked connection. Not an Ogg file.
- Opus runs at 48 kHz internally. The receiver decodes to PCM16 before the ring, the pump, or the device.
- Voice about 24 kbps mono. A desktop mix closer to 64 kbps stereo.
- The stream writer currently sizes every chunk as stereo (`frames * 2`). Opus framing uses the session channel count.

Talk-back is both routes open at once. Echo control stays on the PCM, after decode and
before encode. That reverse reference is not this slice.

## Todos

1. Done. `pm::audio::opus_stream` in `include/pm/audio/opus_stream.hpp` and `src/opus_stream.cpp`. libopus 1.5.2 is fetched by `packages/audio.cpp/CMakeLists.txt` and linked private. `DOWNLOAD_EXTRACT_TIMESTAMP` is set only on CMake 3.24 or newer. The Android NDK cmake is 3.22 and treats that option as a broken URL. `.\build\dev\pm-audio.exe selftest --suite opus` is green: 23 checks, 0 failed. A 48 kHz mono tone, a 16 kHz mono tone, a 48 kHz stereo tone, a short PCM buffer, a packet that is not 20 ms, and a length prefix that waits until the payload arrives. A zero length is a fault.
2. Done. From `packages/server.cpp`, `node ..\audio.cpp\scripts\cmake.mjs --build build --target pm-server`, then `.\build\pm-server.exe audio selftest`. It prints `{"ok":true,"role":"audio","checks":5}`: a fed stream as Opus (two 20 ms packets, decoded RMS above 1000), the same stream as PCM, `codec=nope` is 400, one good Opus frame posted while the sink is idle is 409, and two zero bytes are 400. No mic and no speaker. One encoder per GET subscriber.
3. Done. Voice, from Mic to Remote Audio, on the phone: codec PCM or Opus, send rate (take, 8, 12, 16, 24, 48 kHz), and Opus bitrate. PCM at the take rate is the default. Installed on the RMX3840. `node android/tanit/scripts/run-android-tests.cjs opus` finished 4 tests there: the native suite, one 16 kHz frame, a short buffer, and the rate and bitrate clamps. `adb logcat -s tanit-remote-play` prints one `open`, a `flow` line every five seconds (`bytes`, `kbps`, `rtt`, `drop`, `underrun`, `fails`, `gaps`, `queued`), and a line on a failed post, a gap longer than that post, computer frame drops, or speaker underruns. A single failed post keeps going. Eight failures, or four seconds without a success, stops the send.
4. Next. Rebuild the node the phone talks to, then walk a live take. The Opus play and stream edge is in `node_audio.cpp`. The running tray process predates it, so a phone Opus post is still played as PCM. After that rebuild: PCM at another rate, then Opus, with `tanit-remote-play` open. `fail` is a lost post, `gap` is a stall longer than the post, `drop` is the computer ring refusing frames, `underrun` is the speaker running dry.
5. Monitor is the first computer-to-phone caller that can ask. Voice Monitor, when the source is the computer: codec PCM or Opus, rate (source, 16, 24, 48 kHz), and Opus bitrate. PCM at the computer's own rate is the default. The pump decodes before the detector. If the phone asked for Opus and the node answers PCM, the stream is closed. That keeps a 3G or Tailscale link from pulling raw PCM by mistake. The node writes about 100 ms of Opus packets at a time. A dry computer stream warns at 8 s and raises the disconnect alarm at 20 s. A closed socket still alarms immediately. `tanit-audio-pipe` adds one `link` line every five seconds: `codec`, `kbps`, `wire`, `decoded`, `gap`. Recorder, translator, screen capture, and PhoneListen still send `Accept: application/octet-stream`. The running tray process still has to be rebuilt before a live Opus stream decodes.
6. Later. A group room is another caller of these routes, one stream and one encoder per peer. tanit-cli listen and send comes after the live node speaks Opus. `audio play` in `src/cli/pm_image_cmd_audio.cpp` is a local file. Talk-back echo stays on the PCM, after decode and before encode.

## Callsites

Change with the codec. They must keep a PCM default.

Desktop, the edge:

- `packages/server.cpp/src/node-features/audio/node_audio.cpp` — `GET /v1/audio/stream` writes PCM, or one Opus encoder per subscriber. `POST /v1/audio/play` decodes `audio/opus` before `SinkHost::push`. `play/start` and `play/stop` stay JSON.
- `packages/audio.cpp/src/source_host.cpp` — `subscribe`, `pull_cursor`, `PcmRing`. Do not put Opus in the ring.
- `packages/audio.cpp/src/sink_host.cpp` — `SinkHost::push`. Decode first.
- `packages/audio.cpp/include/pm/audio/stream_gap.hpp` — underrun is a decoded-PCM byte count. An Opus packet is not a short PCM read.

Phone, listen. The pump decodes when the response says Opus, then callers read PCM. A request for Opus that comes back as PCM is closed.

- `android/tanit/app/src/main/kotlin/com/polymech/pmimage/chat/DesktopAudio.kt` — `Accept: application/octet-stream`, then `X-Audio-*` and the body. `DesktopAudioPump.read` is the PCM source.
- `android/tanit/app/src/main/kotlin/com/polymech/pmimage/audio/MonitorService.kt` — `feedDesktop` copies pump PCM into `nativeMonitorFeed`.
- `android/tanit/app/src/main/kotlin/com/polymech/pmimage/audio/RecorderService.kt` — `recordDesktop`.
- `android/tanit/app/src/main/kotlin/com/polymech/pmimage/audio/TranslatorService.kt` — `feedDesktop`.
- `android/tanit/app/src/main/kotlin/com/polymech/pmimage/chat/ScreenCaptureService.kt` — its own pump.
- `android/tanit/app/src/main/kotlin/com/polymech/pmimage/audio/PhoneListen.kt` — Voice "To Phone".

Phone, send:

- `android/tanit/app/src/main/kotlin/com/polymech/pmimage/audio/DesktopPlayback.kt` — `startMic` can post PCM or length-prefixed Opus. `startSpeech`, `playFiles`, and `playUri` stay PCM. `open` and `postStop` stay JSON.

Leave alone:

- `packages/audio.cpp/src/monitor.cpp` — `Station::push` and `ClipSink::push` take PCM16. Decode before them.
- `src/audio/audio_apm_host.cpp` — `process_capture` and `process_render` take PCM. The reverse stream for talk-back is later.
- `packages/audio.cpp/cli/main.cpp` — local `pm-audio`. The LAN smoke client is tanit-cli, not this binary.


## Setup

### Start Tanit Node Service (VFS & Audio)
```
tanit-cli --log-level trace node serve --lan --host 0.0.0.0 --port 8092 --lan-port 8093 --serve-api-key test
```

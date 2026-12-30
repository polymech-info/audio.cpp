# TinyASR — Telegram on-device speech recognition

Engineering handover · 30 December 2026 · Research complete, integration not started

**Goal** — Add Telegram’s TinyASR as a local STT engine beside whisper.cpp, using the 16 kHz mono capture path that already exists. Live dictation should stream partials. File and utterance transcription should run offline on CPU.

**First milestone** — Load one language pack, transcribe a 16 kHz WAV through the C API, and return text plus word timestamps. Then wire `--provider tinyasr` on `audio record --from-wav`. Live `audio record --stt` and `voice listen` come after that.

Sources inspected for this handover: Hugging Face `TelegramMessenger/TinyASR`, GitHub `dkaraush/tinyasr` (`README.md`, `Cargo.toml`, `include/tinyasr.h`, `include/tinylid.h`, `LICENSE`), the published benchmark page, `packages/audio.cpp` STT helpers, host `src/cli/pm_image_cmd_audio.cpp`, `src/core/pcm_stt_feeder.*`, `src/audio/voice/voice_session.cpp`, and `src/core/local_model_catalog.cpp`.

## 1. Assignment for the implementing agent

Inspect the current trees before choosing interfaces. Wire keys, CLI provider ids, and existing whisper / ElevenLabs / proxy / Windows paths stay as they are. TinyASR is a new local provider.

| Area | Trace or verify | Evidence and decision |
|---|---|---|
| Capture PCM | `k_capture_sample_rate` is 16000. `PcmSttFeeder` emits 16 kHz mono int16. Whisper already converts int16 → float `/ 32768`. | Reuse that conversion. TinyASR wants mono float 16 kHz in `[-1, 1]`. |
| WAV helpers | `pm::stt::read_wav_16k` in `include/pm/audio/stt/wav.hpp` already returns 16 kHz float mono. | File path can call `read_wav_16k` then `tinyasr_file_*`. |
| Local STT today | whisper.cpp is batch. `audio record` waits until capture ends. `voice listen` transcribes completed utterances as PCM. ElevenLabs is the live streaming STT in `audio record`. | TinyASR can serve both batch and live. Keep whisper as the GPU / large-model path. |
| Model catalog | Host catalog in `src/core/local_model_catalog.cpp`. Library does not download models. Search roots: `${MODELS_DIR}`, `exe/../models`. | Stage `.tzf`, `silero_vad.onnx`, optional `tinylid.bin` and `tinypar.tpar` under a `tinyasr/` folder. Host catalog, library probe. |
| Build | `pm-audio-lib` links whisper only when a `whisper` target already exists. Package does not FetchContent engines. | Same rule: parent supplies a prebuilt `tinyasr` static lib, or a `PM_AUDIO_TINYASR_ROOT`. Do not vendor a second Rust toolchain into a standalone package build unless asked. |
| Android | APK keeps Kotlin speech recognizer. `PM_AUDIO_SPEECH_CLIENTS` is off. JNI already calls `pm-audio-lib`. | Desktop first. Phone later: pin the calling thread to big cores, then `tinyasr_set_threads`. |
| License | Current upstream is Apache 2.0 for code and weights. Silero VAD is MIT. Training data is YODAS v3, CC BY 3.0. | Ship the Apache NOTICE. Ignore older third-party notes that still say GPL-3.0; those describe the pre-29 Dec 2026 drop. |

Return a small implementation plan mapped to these findings. Keep whisper, proxy, ElevenLabs, and Windows AI working.

## 2. What TinyASR is

TinyASR is Telegram’s on-device ASR library and model collection. It powers offline dictation and local voice-message transcription in Telegram Android 13.4+. The public drop is:

- Models: [https://huggingface.co/TelegramMessenger/TinyASR](https://huggingface.co/TelegramMessenger/TinyASR)
- Runtime: [https://github.com/dkaraush/tinyasr](https://github.com/dkaraush/tinyasr)
- Demo: [https://dkaraush.github.io/tinyasr/web/](https://dkaraush.github.io/tinyasr/web/)
- Benchmark: [https://dkaraush.github.io/tinyasr/benchmark.html](https://dkaraush.github.io/tinyasr/benchmark.html)
- Android integration reference: Telegram-Android `org.telegram.ui.Dictation`

It is a custom CPU runtime for small streaming transducers. Whisper, ONNX Runtime, ggml, and CTranslate2 are outside this engine. The only Whisper piece is `tinylid`, a 4-bit Whisper-tiny encoder used for spoken language identification.

Architecture of the shipped packs, from `checkpoints/manifest.json` and `train/README.md`:

- Older packs: Zipformer encoder + TDT/LSTM decoder (`recipes/zipformer_tdt.json`)
- Newer packs: Zapformer v10 c6 (`recipes/zapformer_c6.json`)
- About 60M parameters, INT4 weights, ~30–38 MiB gzipped per pack
- Runtime file format: TZF7 (`.tzf`). Library version 10 also reads TZF1–TZF6
- Training audio: mono 16 kHz. Transcripts keep capitalization and punctuation

Two decode passes:

1. Streaming greedy decode for live text
2. Full-context beam-4 pass over a finished sentence or file

Output already includes punctuation, capitalization, and word timestamps. Optional `tinypar` (~715 KB gzipped) inserts line and paragraph breaks. Built-in Silero VAD (v5 or v6) skips silence. An end-of-turn head fires at pauses.

The recognizer takes exactly one language code per session. It never guesses. Auto-detect is a separate `tinylid` call before recognition.

## 3. Runtime

### 3.1 Library

| Item | Value |
|---|---|
| Language | Rust, edition 2024 (`Cargo.toml` `edition = "2024"`). Needs a current rustc (1.85+) |
| Crate types | `rlib`, `staticlib`. Default artifact: `target/release/libtinyasr.a` (Unix) or `tinyasr.lib` (MSVC) |
| Features | `std` (default), `c-api` |
| Dependencies | None in `Cargo.toml`. Release profile: `opt-level = 3`, thin LTO, `codegen-units = 1`, `panic = "abort"` |
| Host API | C: `include/tinyasr.h`, `include/tinylid.h`. Also a WASM build |
| Official CLI | None. Upstream stops at the static library and headers |
| GPU | CPU only |
| SIMD | ARM `i8mm`, `dotprod`, NEON. x86_64 AVX-512 VNNI, AVX-VNNI, AVX2, AVX. WASM SIMD128 and Relaxed SIMD |
| Threading | Default: the calling thread. `tinyasr_set_threads(m, n)` starts `n - 1` extra threads. Or install your own `parallel_for`. Results are bit-identical for any thread count |
| Object safety | One session or file object is not thread-safe. A loaded model may serve several sessions |
| Builds without `std` | Single thread. `tinyasr_set_threads` and `tinyasr_set_parallel_for` do nothing |

Use the performance-core count. Mixing big and little cores is often slower than the big cores alone. Measured in the header: Snapdragon 8 Elite, 2 threads on 2 prime cores ~1.5×; Apple M5 Pro, 4 threads ~2× on files and ~1.7× streaming.

On Android, pin the calling thread to cores whose `cpu_capacity` is close to the maximum, then pass that core count. Extra threads inherit the caller’s affinity.

On Apple, run calls on a high-QoS thread and set threads to `hw.perflevel0.physicalcpu`, or install GCD `dispatch_apply_f` through `tinyasr_set_parallel_for`.

Windows: build with the MSVC Rust toolchain and Visual Studio C++ tools. Default `staticlib` produces `tinyasr.lib`. A DLL needs `crate-type = ["cdylib"]`. Link the MSVC CRT consistently with the rest of Tanit.

### 3.2 Audio contract

- Input: mono `float`, 16 kHz, samples in `[-1, 1]`
- Live chunk size: `tinyasr_chunk_ms(m)`, typically 320 or 640 ms depending on the pack
- Internal streaming frame: 40 ms (640 samples). The last frame is zero-padded
- `tinylid_predict` accepts 1–768 kHz and resamples to 16 kHz. `tinylid_detect` and `tinylid_speech` expect 16 kHz
- Returned strings are UTF-8 JSON owned by the object, valid until the next call on that object
- Every function accepts NULL and then does nothing

Tanit capture is already 16 kHz (`pm::audio::constants::k_capture_sample_rate`). Recording may still be 48 kHz stereo (`k_recording_sample_rate`). `PcmSttFeeder` downmixes and resamples to 16 kHz mono int16 for STT. Convert those samples the same way `voice_session.cpp` does for whisper:

```cpp
pcm_f[i] = static_cast<float>(pcm[i]) / 32768.f;
```

### 3.3 Memory and speed

Published figures disagree. Treat them as ranges, then measure on the target machine.

| Source | Speed | Memory |
|---|---|---|
| Hugging Face card | ~39× realtime Galaxy Z Fold7; ~120× Apple M5 Pro, 4 threads, beam=4 | ~100 MiB RAM |
| GitHub README | ~48× Fold7; ~155× M5 Pro, 4 threads, beam=4 | ~120 MiB RAM |
| Independent Mac test (M5 Max, 4 threads, 28 Dec 2026 build) | 206× on short English clips; 132× on an 8-minute reading; 47× single-thread on the reading | 59 MiB loaded; 288 MiB peak on the reading; 270–586 MiB live |

File transcription keeps ~2–3 MiB of audio RAM even on hour-long clips, because the file API uses a bounded sliding window.

CPU vs CPU, TinyASR is far ahead of whisper.cpp. On the independent Mac test, whisper.cpp tiny 5-bit on CPU 4 threads did 34× on the long reading; TinyASR did 132×. Once whisper.cpp uses a Mac GPU, the long-recording gap closes. TinyASR has no GPU path.

Do not size a mobile feature on the 46 MB loaded-weights figure. Plan for a few hundred MiB while recognizing, and measure.

Live latency from that same test: first text after speech starts, median 0.64–1.00 s. Chunk work median 22–60 ms. The last word of a `partial` is often wrong and is corrected one chunk later. Show it as unstable, or hold it back.

### 3.4 Accuracy

Telegram’s own FLEURS / Common Voice numbers, English pack `en-ru-uk`, 31.9 MiB:

| Language | FLEURS WER | Common Voice 17 WER |
|---|---|---|
| English | 7.8 | 13.5 |
| Russian | 5.1 | 7.6 |
| Ukrainian | 6.5 | 8.6 |
| German | 7.7 | 9.4 |
| Spanish | 5.7 | 8.9 |
| French | 8.8 | 13.6 |

The independent Mac test, 200 FLEURS clips, scored with Whisper’s normalizer:

| Model | Size | English WER | German WER | Spanish WER |
|---|---|---|---|---|
| TinyASR | 32 MB | 10.67 (`en-es-it-pt`) / 9.05 (`en-ru-uk`) | 9.04 | 5.80 |
| Whisper tiny 5-bit | 32 MB | 14.17 | 30.13 | 18.21 |
| Whisper base 5-bit | 60 MB | 10.06 | 20.17 | 10.91 |
| Whisper small 5-bit | 190 MB | 7.06 | 11.31 | 5.59 |
| Whisper large-v3-turbo 5-bit | 574 MB | 5.58 | 7.69 | 3.21 |

At equal file size, TinyASR beats Whisper tiny by a wide margin outside English. English on `en-ru-uk` sits near Whisper base. Larger Whisper files still win. Our catalog’s recommended local model is `large-v3-turbo` (~1.6 GB). TinyASR is the small offline / live CPU option, beside that path.

English accuracy depends on the pack. Prefer `en-ru-uk` when English is the main language. `en-es-it-pt` covers four languages in one download and costs about 1.6 WER points on English.

TinyASR has no translation and no speaker labels. Diarization stays on ElevenLabs / Tanit Scribe.

## 4. C API

Library version from `tinyasr_version()` is 10. Version 10 takes one language per recognition.

### 4.1 Load

```c
tinyasr_models *tinyasr_load(const uint8_t *asr, size_t asr_len,
                             const uint8_t *vad, size_t vad_len,
                             char *err, size_t err_len);
tinyasr_models *tinyasr_load_file(const char *asr_path, const char *vad_path,
                                  char *err, size_t err_len);
int tinyasr_set_para(tinyasr_models *m, const uint8_t *para, size_t para_len,
                     char *err, size_t err_len);
int tinyasr_set_para_file(tinyasr_models *m, const char *para_path,
                          char *err, size_t err_len);
void tinyasr_free(tinyasr_models *m);
```

`tinyasr_load` copies the buffers. `tinyasr_load_file` streams the `.tzf` one tensor at a time so the raw file is not held beside the packed model. Prefer the file loader on desktop.

VAD file: uncompressed `silero_vad.onnx` (v5 or v6). A corrupt file or a format the compiled engine cannot read returns NULL with a reason. It does not crash.

Languages come from the pack: `tinyasr_lang_count` / `tinyasr_lang`. Codes are case-insensitive. Pass the exact variant when script matters: `uz-Latn`, `uz-Cyrl`, `ku-Kurmanji`, `ku-Sorani`. A bare `uz` picks the pack’s first variant.

Call `tinyasr_set_threads` or `tinyasr_set_parallel_for` after load, while no session or file is running.

### 4.2 Live session

```c
tinyasr_session *tinyasr_session_new(const tinyasr_models *m, const char *lang,
                                     double (*clock)(void), uint32_t beam,
                                     int low_cpu, char *err, size_t err_len);
const char *tinyasr_session_push(tinyasr_session *s, const float *pcm, size_t n);
const char *tinyasr_session_finish(tinyasr_session *s);
void tinyasr_session_set_context(tinyasr_session *s, const char *title,
                                 const char *description, const char *caption,
                                 float score);
void tinyasr_session_free(tinyasr_session *s);
```

- `lang`: exactly one code. NULL, `""`, or `"en,ru"` is an error
- `clock`: monotonic seconds, or NULL
- `beam`: 0 means default 4. 1 is greedy. Streaming text is always greedy; beam applies to full-context re-decodes
- `low_cpu`: non-zero saves CPU on low/mid-range devices

`push` / `finish` return a JSON array of events:

```json
{"type":"commit","words":[{"text":"Hello,","start":0.52,"end":0.9}]}
{"type":"partial","open":[...],"tail":[...]}
{"type":"eou","at":3.1,"p":0.93}
{"type":"replace","words":[...]}
```

- `commit`: final words, append
- `partial`: words that may still change. Replace the previous partial
- `eou`: end-of-turn at a pause. `p > 0.5` means the sentence ends
- `replace`: at finish, when `tinypar` is loaded, replaces committed words with paragraph-formatted text

Context biasing (`title`, `description`, `caption`) is optional. Default score 1.5. Common one-piece words are filtered with the pack BPE vocabulary. This maps cleanly onto a chat title or contact name.

### 4.3 File transcription

```c
tinyasr_file *tinyasr_file_new(const tinyasr_models *m, const char *lang,
                               uint32_t beam, char *err, size_t err_len);
void tinyasr_file_push(tinyasr_file *f, const float *pcm, size_t n);
void tinyasr_file_finish(tinyasr_file *f);
const char *tinyasr_file_next(tinyasr_file *f);
float tinyasr_file_progress(const tinyasr_file *f);
float tinyasr_file_position(const tinyasr_file *f);
void tinyasr_file_free(tinyasr_file *f);
```

File mode runs only the full-context pass. Push any chunk size. Drain `tinyasr_file_next` until NULL. After `tinyasr_file_finish`, drain again until NULL. Each piece is a JSON array of `{"text","start","end"}` in seconds.

This is the path for `audio record --from-wav`, post-record transcription, and `voice listen` utterances.

### 4.4 Language identification

```c
TinylidModel *tinylid_load(const uint8_t *model, size_t len);
int32_t tinylid_set_vad(TinylidModel *m, const uint8_t *vad, size_t len);
int32_t tinylid_detect(const TinylidModel *m, const float *audio, size_t n,
                       const char *candidates, char *lang_out, size_t lang_len,
                       float *p_out);
```

`tinylid.bin` is ~3.9 MiB gzipped, 78 languages. Call `tinylid_set_vad` so detection hears speech only. Live: wait until a few seconds of speech exist, then detect once. File: the first 30 s of speech is enough. Then open the TinyASR session with that one code.

If language is already known from settings or `--language`, skip `tinylid`.

### 4.5 Minimal file loop

```c
char err[512];
tinyasr_models *m = tinyasr_load_file("en-ru-uk.tzf", "silero_vad.onnx", err, sizeof err);
tinyasr_set_threads(m, 4);
tinyasr_file *f = tinyasr_file_new(m, "en", 0, err, sizeof err);
while (/* more 16 kHz float samples */) {
    tinyasr_file_push(f, chunk, n);
    const char *piece;
    while ((piece = tinyasr_file_next(f)) != NULL) { /* parse words */ }
}
tinyasr_file_finish(f);
while ((piece = tinyasr_file_next(f)) != NULL) { /* parse words */ }
```

Decompress `.tzf.gz` before load. The runtime wants uncompressed `.tzf`.

## 5. Models to stage

Hugging Face `models/` as of the initial release. Sizes are gzipped download sizes from the model tree.

Shared files, required or optional for every pack:

| File | Size | Role |
|---|---|---|
| `silero_vad.onnx.gz` | 1.94 MB | Required with every ASR pack |
| `tinylid.bin.gz` | 3.88 MB | Optional spoken LID, 78 languages |
| `tinypar.tpar.gz` | 715 KB | Optional paragraph breaks |

Language packs:

| Pack | Size | Architecture |
|---|---|---|
| `am.tzf.gz` | 36.7 MB | zapformer |
| `ar.tzf.gz` | 31.3 MB | zipformer |
| `be.tzf.gz` | 36.8 MB | zapformer |
| `bg-sr-hr-bs-sl-mk.tzf.gz` | 36.8 MB | zapformer |
| `bn.tzf.gz` | 35.8 MB | zapformer |
| `el.tzf.gz` | 35.8 MB | zapformer |
| `en-es-it-pt.tzf.gz` | 32.2 MB | zipformer |
| `en-fa.tzf.gz` | 30.1 MB | zipformer |
| `en-km.tzf.gz` | 30.1 MB | zipformer |
| `en-ru-uk.tzf.gz` | 33.4 MB | zipformer |
| `fa.tzf.gz` | 35.8 MB | zapformer |
| `fr-de.tzf.gz` | 32.3 MB | zipformer |
| `gu-bn-pa-si-or-as.tzf.gz` | 38.3 MB | zapformer |
| `he.tzf.gz` | 37.8 MB | zapformer |
| `hi-mr-ur.tzf.gz` | 31.8 MB | zipformer |
| `hu-fi-et.tzf.gz` | 37.8 MB | zapformer |
| `id-ms.tzf.gz` | 31.3 MB | zipformer |
| `ja.tzf.gz` | 38.8 MB | zapformer |
| `ka-hy.tzf.gz` | 36.8 MB | zapformer |
| `kk-ky.tzf.gz` | 37.8 MB | zapformer |
| `ko.tzf.gz` | 37.8 MB | zapformer |
| `ku.tzf.gz` | 36.8 MB | zapformer |
| `lt-lv.tzf.gz` | 36.8 MB | zapformer |
| `mn.tzf.gz` | 36.7 MB | zapformer |
| `my.tzf.gz` | 35.8 MB | zapformer |
| `nl-sv-no-da-is-af.tzf.gz` | 38.3 MB | zapformer |
| `pl-cs-sk.tzf.gz` | 31.8 MB | zipformer |
| `ro-sq.tzf.gz` | 36.8 MB | zapformer |
| `ta-te-kn-ml.tzf.gz` | 38.7 MB | zapformer |
| `tg.tzf.gz` | 36.7 MB | zapformer |
| `th-lo.tzf.gz` | 36.8 MB | zapformer |
| `tk.tzf.gz` | 36.8 MB | zapformer |
| `tr-az.tzf.gz` | 31.3 MB | zipformer |
| `tt-ba.tzf.gz` | 37.8 MB | zapformer |
| `uz.tzf.gz` | 34.2 MB | zipformer |
| `vi.tzf.gz` | 36.8 MB | zapformer |
| `yue.tzf.gz` | 39.7 MB | zapformer |
| `zh.tzf.gz` | 37.2 MB | zipformer |

Default desktop pack: `en-ru-uk` for English, plus `silero_vad.onnx`. Add `tinylid` when the UI offers auto language. Add `tinypar` when subtitle or long-transcript output wants paragraphs.

Suggested on-disk layout, matching other local models:

```text
${MODELS_DIR}/tinyasr/en-ru-uk.tzf
${MODELS_DIR}/tinyasr/silero_vad.onnx
${MODELS_DIR}/tinyasr/tinylid.bin
${MODELS_DIR}/tinyasr/tinypar.tpar
```

The library does not download. Host catalog and the existing model installer own fetch, gzip decompress, and probe. Record `runtime_sha256` from `checkpoints/manifest.json` when pinning a pack.

Float32 checkpoints and train/QAT scripts live on the same Hugging Face repo. Fine-tuning needs Linux, CUDA, PyTorch, k2, and icefall. That is out of scope for the first integration.

## 6. Current Tanit audio STT stack

`pm-audio-lib` owns portable STT helpers. Host `speech_factory` and `pm_image_cmd_audio.cpp` own provider selection.

### 6.1 Engines

| Provider id | Where it runs | Live in `audio record` | Notes |
|---|---|---|---|
| `whisper` | Local whisper.cpp / ggml | Batch after capture | GPU default, CPU fallback. Catalog `tiny` ~75 MB through `large-v3-turbo` ~1.6 GB. CLI default `base.en` |
| `elevenlabs` | Cloud Scribe | Yes, `scribe_v2_realtime` | `PcmSttFeeder` → `ElevenLabsSTT::send_pcm`. Host RMS VAD can `commit()` |
| `tanit` / `openai` / `openrouter` | Proxy batch | Batch after capture | OpenRouter default `openai/whisper-large-v3-turbo`. OpenAI default `gpt-4o-mini-transcribe` |
| `windows` | Windows AI speech | Batch after capture | Packaged app only (`systemAIModels`) |

`--from-wav` accepts batch providers: whisper, tanit, openrouter, windows. ElevenLabs realtime is rejected there. Diarize needs elevenlabs or tanit.

`voice listen` (`docs/asr-commands.md`) segments utterances with RMS VAD, then calls the selected STT adapter. Local whisper receives 16 kHz PCM through `whisper_local_transcribe_pcm`. The ggml context is cached as `whisper:stt` on run-IPC `loaded_models`.

Android does not install `VoiceAdapters`. Kotlin keeps the speech recognizer.

### 6.2 Files that matter

| Path | Role |
|---|---|
| `packages/audio.cpp/include/pm/audio/constants.hpp` | `k_capture_sample_rate = 16000` |
| `packages/audio.cpp/include/pm/audio/stt/wav.hpp` | `read_wav_16k` → float mono 16 kHz |
| `packages/audio.cpp/include/pm/audio/stt/whisper.hpp` | Whisper options, PCM and WAV entry points, plugin table |
| `packages/audio.cpp/src/stt/whisper_infer.cpp` | whisper.cpp inference, GPU fallback, loaded-model list |
| `packages/audio.cpp/src/stt/whisper_wav.cpp` | WAV read, downmix, linear resample to 16 kHz |
| `packages/audio.cpp/CMakeLists.txt` | Links `whisper` only when the parent already built it |
| `src/core/pcm_stt_feeder.*` | Capture → 16 kHz mono int16 |
| `src/cli/pm_image_cmd_audio.cpp` | `audio record` / `--from-wav` provider switch |
| `src/audio/speech_factory.*` | Host provider resolve and whisper CLI options |
| `src/audio/voice/voice_session.cpp` | Utterance PCM → whisper |
| `src/core/local_model_catalog.cpp` | Whisper ggml catalog and search roots |
| `src/audio/audio_constants.hpp` | Proxy provider ids. Local ids `whisper` and `windows` |

Capture callback rule: do not run TinyASR on the miniaudio callback. `audio record` already feeds ElevenLabs from `on_pcm` through `PcmSttFeeder`. A TinyASR live session should take the same 16 kHz frames on a worker, or at least off the device callback if a push can take tens of milliseconds.

### 6.3 Cue mapping

Whisper cues use centiseconds (`t0_cs`). TinyASR word times are seconds. Convert with `t_ms = llround(start * 1000)`. Existing subtitle writers (`pm::subs::Cue`, SRT/VTT) already consume millisecond cues. `cues_from_whisper_detail` in `pm_image_cmd_audio.cpp` is the host pattern to copy.

## 7. Proposed integration

Keep the same split as whisper: portable engine wrapper in `packages/audio.cpp`, host catalog / CLI / settings on Tanit.

### 7.1 Package

Add, behind a parent-supplied library:

- `include/pm/audio/stt/tinyasr.hpp`
- `src/stt/tinyasr_infer.cpp` — RAII over `tinyasr_models` / session / file, JSON parse into a small transcript type
- `src/stt/tinyasr_probe.cpp` — find `.tzf` + `silero_vad.onnx` under the models dir
- Optional `src/stt/tinylid.cpp`

Suggested types, following package naming:

```cpp
struct TinyAsrWord {
    std::string text;
    std::int64_t t0_ms = 0;
    std::int64_t t1_ms = 0;
};

struct TinyAsrTranscript {
    std::string text;
    std::string language;
    std::vector<TinyAsrWord> words;
};

struct TinyAsrOptions {
    std::string language;   // required; empty means run tinylid if loaded
    int n_threads = 0;      // 0 = performance-core default
    int beam = 0;           // 0 = library default 4
    bool paragraphs = false;
};
```

Entry points:

- `tinyasr_probe_model_path`
- `tinyasr_local_transcribe_pcm_detailed` — file API, for WAV and utterances
- `tinyasr_session_*` wrappers — live record
- `tinyasr_local_preload` / unload, listed like `whisper:stt`

CMake: `PM_AUDIO_TINYASR_ROOT` pointing at a tree with `include/tinyasr.h` and the built static lib. If the parent already created a `tinyasr` target, link that. Standalone `pm-audio` stays without TinyASR unless that root is set. Same policy as whisper and ONNX: this package does not FetchContent the engine.

Windows link note: a Rust `staticlib` built with MSVC needs the matching CRT. Prefer building TinyASR with the same toolchain Tanit uses.

A plugin DLL is optional later, matching `PM_AUDIO_WHISPER_PLUGIN`. First cut can link the static lib when the feature is on.

### 7.2 Host

- Provider id: `tinyasr`. Local, no API key, same as `whisper`
- `audio record --provider tinyasr`
- `--model` selects a pack id (`en-ru-uk`) or a `.tzf` path
- `--language` is required unless `tinylid` is installed. `auto` runs LID once, then opens the session
- `--threads` already exists for whisper. Reuse it for TinyASR CPU threads
- `--backend gpu` stays whisper-only. TinyASR ignores GPU flags or rejects them with a clear error
- Live `audio record --stt --provider tinyasr` uses the session API and prints `partial` / `commit` the way ElevenLabs prints live text
- After stop, optional second file pass if the live beam was greedy and the user asked for the accurate transcript
- `voice listen --provider tinyasr` transcribes each completed utterance with the file API. Built-in Silero VAD can sit beside the existing RMS segmenter; keep the current utterance boundary for v1 so wake matching stays unchanged
- `audio info --models` lists installed `.tzf` packs
- Default local model for this provider: `en-ru-uk`

`speech_factory` stays on the host. Add `tinyasr` to the local-provider check next to `whisper` and `windows`.

### 7.3 Android, later

Telegram’s reference is `tinyasr_jni.c` plus `DictationAsr` / `DictationLid`. Our APK currently keeps Kotlin’s recognizer. A later cut can link the same C API into `pm_image_jni`, pin to big cores, and keep Kotlin as fallback. Do not start that until desktop file transcription works.

### 7.4 Out of scope for v1

- Fine-tuning or QAT
- WASM / browser
- Replacing whisper large-v3-turbo as the high-accuracy desktop default
- Diarization, translation
- Changing ElevenLabs, proxy, or Windows AI contracts
- Running recognition on the capture callback

## 8. Build the upstream runtime

```bash
git clone https://github.com/dkaraush/tinyasr.git
cd tinyasr
cargo build --release --features c-api
```

Headers: `include/tinyasr.h`, `include/tinylid.h`.  
Library: `target/release/libtinyasr.a` or `tinyasr.lib`.

Download one pack:

```bash
hf download TelegramMessenger/TinyASR models/en-ru-uk.tzf.gz --local-dir .
hf download TelegramMessenger/TinyASR models/silero_vad.onnx.gz --local-dir .
```

Gunzip before `tinyasr_load_file`.

Pin the engine revision in the parent build the way Telegram Android pins `TMessagesProj/jni/tinyasr`. Record `tinyasr_version()` (currently 10) next to the pack format.

## 9. License and attribution

As of 29–30 December 2026, `tinyasr`, the quantized `models/`, and the float32 checkpoints are Apache License 2.0. `Cargo.toml` and the Hugging Face card agree. Silero VAD is MIT. Training data is primarily YODAS v3 (ESPnet, CC BY 3.0). The Uzbek model was trained with kotib.ai.

Ship:

- Apache 2.0 license text
- NOTICE / attribution for YODAS and Silero
- The kotib.ai credit if the Uzbek pack is distributed

Some articles and extracted Telegram APK trees still say GPL-3.0-or-later. That was the earlier public license. Use the current `LICENSE` file from `dkaraush/tinyasr` and the Hugging Face card.

## 10. Test plan

1. Build `libtinyasr` and load `en-ru-uk.tzf` + `silero_vad.onnx`. `tinyasr_version()` returns 10.
2. Transcribe a short English 16 kHz WAV through the file API. Text is non-empty. Word `start`/`end` increase.
3. Feed the same audio as int16 through the Tanit conversion and get the same text.
4. `audio record --from-wav clip.wav --stt --provider tinyasr --language en` writes transcript and cues.
5. Live session: speak, see a `partial`, then a `commit`. Stop produces a final transcript.
6. `--language auto` with `tinylid` picks `en` on English speech and refuses to open a session when there is no speech.
7. Missing pack prints the same style of not-found message whisper uses, listing probed paths.
8. whisper, ElevenLabs, tanit, and windows providers still run.
9. Measure peak RAM and realtime factor on the Windows desktop CPU. Record the numbers next to the published ranges in this doc.

## 11. Open decisions

| Decision | Default if nobody objects |
|---|---|
| Static link vs plugin DLL | Static link for the first desktop cut |
| Default pack | `en-ru-uk` |
| Live path second-pass file decode | Off for v1. Live session `finish` is enough |
| `tinypar` | Off unless subtitles or `--json` ask for paragraphs |
| `voice listen` VAD | Keep RMS utterance segmentation. TinyASR VAD stays inside the engine |
| Android | After desktop file + live CLI |

## 12. References

- Hugging Face card and model tree: `TelegramMessenger/TinyASR`
- Runtime and C headers: `https://github.com/dkaraush/tinyasr`
- Train / architecture notes: `train/README.md` on the Hugging Face repo
- Benchmark table: `https://dkaraush.github.io/tinyasr/benchmark.html`
- Independent whisper.cpp comparison, 29 Dec 2026: Aleksei Aleinikov, TinyASR vs whisper.cpp on a Mac
- Tanit voice command center: `packages/audio.cpp/docs/asr-commands.md`
- Tanit speech engines: `packages/audio.cpp/docs/architecture/architecture.md`

# Analysis visuals (portable vs host)

The FFT engine (`Analyzer`, `PatternTracker`, `AnalysisLimits`, `PcmListenSink`) already
lives in `pm-audio-lib`. **Drawing** does not: desktop uses CUI immediate-mode canvases;
Android uses Jetpack Compose `Canvas`. Both should consume the same prepared buffers from
`pm::audio::analysis::visual` (`include/pm/audio/analysis/visual.hpp`).

## What stays in the package

| Piece | Header | Role |
| --- | --- | --- |
| Band pick (LF vs full) | `visual.hpp` | `spectrum_display_band()` |
| Plot mapping | `visual.hpp` | Hz and dB ↔ fraction / pixel x |
| Temporal smooth | `visual.hpp` | `smooth_spectrum_bins()` |
| Waterfall decimation | `visual.hpp` | `WaterfallGrid` rows of heat 0..1 |
| Heat palette | `visual.hpp` | `heat_color()` → RGBA8 |
| Peak info stats | `visual.hpp` | `frame_stats()` / `push_session()` |

Hosts still own: axis labels, fonts, gestures, limits UI, pattern tables, transport.

## What stays in the host (for now)

- **voice-recorder**: `analysis_view.c` CUI painters (`paint_spectrum`, `paint_waterfall`, …),
  limits panel, tracking list, timeline, monitor transport.
- **analysis_session.cpp**: PCM queue + worker thread (candidate to move to
  `pm::audio::analysis::AnalysisHost` later).
- **Android**: `RecorderActivity` waveform bars, `LiveLevelMeter` 16-band stub, JSON level
  polls from capture/recorder JNI.

Do not link CUI into the APK. Do not fork analyzer math in Kotlin.

## Android: recorder / monitor widget

Target UX (Voice / Recorder preset):

1. **Collapsed** — card with peak/RMS/duration (today) plus optional mini spectrum strip fed
   by `visual` heat or bar decimation; **stats rail** from `PeakSessionStats` (max/mean/min/avg
   for freq and level).
2. **Expanded** — taller plot inside the card (spectrum or waterfall).
3. **Double-tap** — fullscreen plot (`AnalysisFullscreenActivity` or dialog); same composables,
   new `Modifier.fillMaxSize()`; back / double-tap exits.

Suggested pipeline:

```text
AAudio / recorder worker
  → Analyzer::process (PM_AUDIO_ANALYSIS=ON on Android)
  → JNI poll: metrics + spectrum bins + generation + PeakSessionStats
  → Compose: AnalyzerPlot(expanded, mode, onDoubleTap)
```

CMake: `PM_AUDIO_ANALYSIS=ON` on the APK (`jni_pm_analysis.cpp`). PFFFT fetch runs with
sound trigger; speech clients and file filters stay off.

JNI (implemented):

- `nativeAnalysisBegin` / `nativeAnalysisEnd`
- `nativeAnalysisPumpRecorder` — drains the 16 kHz recorder tap into `Analyzer`
- `nativeAnalysisSnapshot` — JSON metrics + `PeakSessionStats`
- `nativeAnalysisSpectrum(band, maxBins)` — float payload `[binHz, count, gen, …dbfs]`

`RecorderActivity` wires the pump while a take is live and shows `AnalyzerMonitorCard`
(expand + double-tap fullscreen).

Kotlin renders:

- **Spectrum** — `Canvas` polyline or bars from `bins` + `PlotRange`
- **Waterfall** — `Bitmap` or column of `heat_color(u)` rects from `WaterfallGrid` rows
- **Waveform / level pan** — `pm::audio::analysis::visual::LevelHistory` (mono int16 ring +
  30 Hz min/max buckets); hosts query `fill_envelope` for the visible window
- **Stats** — vertical groups (same layout as desktop info rail)

Monitor preset can share the widget with `PcmListenSink` config mirrored in Kotlin
(bandpass / track / envelope); listen stays native, only the plot is shared.

## Desktop migration

Refactor `apps/voice-recorder` to call `visual` for smooth, waterfall push, stats, and
`spectrum_display_band` (C++ from `analysis_session.cpp` or a thin `.cpp` bridge). CUI
painters remain in `analysis_view.c` until optional port to C++.

## ESP32 / constrained hosts

Use the same snapshots with smaller `WaterfallGrid` dimensions and skip pattern UI; stats and
one band of bins fit bounded RAM.
#pragma once

#include <cstdint>

namespace pm::audio::analysis {

inline constexpr std::uint32_t k_max_freq_exclusions = 6;

struct FreqExclusion {
    float lo_hz = 0.f;
    float hi_hz = 0.f;
    bool ignore_harmonics = false;
};

enum class ThresholdMode : std::uint8_t {
    Absolute = 0,
    Adaptive = 1,
    Combined = 2,
};

struct AnalysisLimits {
    bool enabled = true;

    float freq_min_hz = 200.f;
    float freq_max_hz = 4000.f;

    float level_min_dbfs = -65.f;
    float level_max_dbfs = -3.f;
    float snr_min_db = 12.f;
    bool use_level_max = false;
    ThresholdMode threshold_mode = ThresholdMode::Combined;

    float repeat_min_hz = 0.2f;
    float repeat_max_hz = 200.f;
    float min_duration_sec = 0.25f;
    std::uint32_t min_cycles = 8;

    float max_jitter_pct = 5.f;
    float max_drift_hz_sec = 8.f;
    float min_presence_ratio = 0.35f;
    bool stable_only = false;

    std::uint8_t exclusion_count = 0;
    FreqExclusion exclusions[k_max_freq_exclusions]{};
};

float effective_level_threshold_db(const AnalysisLimits& lim, float band_noise_dbfs);

bool carrier_hz_allowed(const AnalysisLimits& lim, float hz);
bool carrier_hz_excluded(const AnalysisLimits& lim, float hz);
bool repetition_hz_allowed(const AnalysisLimits& lim, float hz);

} // namespace pm::audio::analysis
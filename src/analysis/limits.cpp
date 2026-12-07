#include "pm/audio/analysis/limits.hpp"

#include <algorithm>
#include <cmath>

namespace pm::audio::analysis {

float effective_level_threshold_db(const AnalysisLimits& lim, const float band_noise_dbfs)
{
    if (!lim.enabled)
        return -120.f;
    switch (lim.threshold_mode) {
    case ThresholdMode::Absolute:
        return lim.level_min_dbfs;
    case ThresholdMode::Adaptive:
        return band_noise_dbfs + lim.snr_min_db;
    case ThresholdMode::Combined:
    default:
        return std::max(lim.level_min_dbfs, band_noise_dbfs + lim.snr_min_db);
    }
}

bool carrier_hz_excluded(const AnalysisLimits& lim, const float hz)
{
    if (hz <= 0.f)
        return true;
    for (std::uint8_t i = 0; i < lim.exclusion_count && i < k_max_freq_exclusions; ++i) {
        const auto& ex = lim.exclusions[i];
        if (hz >= ex.lo_hz && hz <= ex.hi_hz)
            return true;
        if (!ex.ignore_harmonics)
            continue;
        const float f0 = (ex.lo_hz + ex.hi_hz) * 0.5f;
        if (f0 < 8.f)
            continue;
        for (int n = 1; n <= 32; ++n) {
            const float hf = f0 * static_cast<float>(n);
            if (hf > 22050.f)
                break;
            const float tol = std::max(2.f, hf * 0.012f);
            if (std::abs(hz - hf) <= tol)
                return true;
        }
    }
    return false;
}

bool carrier_hz_allowed(const AnalysisLimits& lim, const float hz)
{
    if (!lim.enabled)
        return true;
    if (hz < lim.freq_min_hz || hz > lim.freq_max_hz)
        return false;
    return !carrier_hz_excluded(lim, hz);
}

bool repetition_hz_allowed(const AnalysisLimits& lim, const float hz)
{
    if (!lim.enabled)
        return true;
    return hz >= lim.repeat_min_hz && hz <= lim.repeat_max_hz;
}

} // namespace pm::audio::analysis
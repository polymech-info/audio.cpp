#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>

namespace pm::audio::dsp {

// Real PFFFT spectrum at a fixed size. Trigger paths use power_legacy() so
// whistle training and detection keep the previous scaling.
class RealSpectrum {
public:
    explicit RealSpectrum(std::size_t fft_size);
    ~RealSpectrum();

    RealSpectrum(const RealSpectrum&) = delete;
    RealSpectrum& operator=(const RealSpectrum&) = delete;

    std::size_t fft_size() const noexcept { return fft_size_; }
    std::size_t bin_count() const noexcept { return bin_count_; }

    float bin_hz(std::uint32_t sample_rate) const noexcept;

    // Matches the former sound_trigger::Spectrum::power() normalization.
    void power_legacy(const std::int16_t* pcm, float* bins, std::size_t bin_capacity) const;

    // One-sided amplitude spectrum in dBFS (Hann coherent gain).
    void amplitude_dbfs(const std::int16_t* pcm, float* bins, std::size_t bin_capacity) const;

    void amplitude_dbfs(const float* normalized_pcm, float* bins, std::size_t bin_capacity) const;

    const float* window() const noexcept { return window_.get(); }
    float window_sum() const noexcept { return window_sum_; }

private:
    std::size_t fft_size_;
    std::size_t bin_count_;
    struct Impl;
    std::unique_ptr<Impl> impl_;
    std::unique_ptr<float[]> window_;
    float window_sum_ = 0.f;
};

inline constexpr float k_pcm_full_scale = 32768.f;

} // namespace pm::audio::dsp
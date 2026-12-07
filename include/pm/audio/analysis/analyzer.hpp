#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>

namespace pm::audio::analysis {

enum class Resolution {
    Fast,
    Normal,
    Precision
};

enum class RpmSource {
    None,
    Acoustic,
    Manual,
    External
};

enum class SpectrumBand : std::uint8_t {
    LowFrequency = 0,
    FullBandwidth = 1,
    Count = 2
};

inline constexpr std::size_t k_max_fft_bins = 4097;
inline constexpr std::size_t k_max_spectral_peaks = 32;

struct Config {
    std::uint32_t sample_rate = 48000;
    std::uint16_t channels = 1;

    Resolution resolution = Resolution::Normal;

    bool track_rpm = true;
    float min_rpm = 300.f;
    float max_rpm = 12000.f;

    bool peak_hold = false;
    float averaging_seconds = 0.5f;
};

struct Peak {
    float hz = 0;
    float dbfs = 0;
    float prominence_db = 0;
};

struct RpmEstimate {
    bool valid = false;
    float rpm = 0;
    float confidence = 0;
    float fundamental_hz = 0;
    RpmSource source = RpmSource::None;
};

struct Metrics {
    std::uint64_t sample_index = 0;
    std::uint64_t timestamp_ns = 0;

    float rms_dbfs = -120.f;
    float peak_dbfs = -120.f;
    float crest_factor = 0.f;
    float kurtosis = 0.f;

    RpmEstimate rpm;

    std::uint64_t dropped_frames = 0;
    std::uint64_t discontinuities = 0;

    bool warming_up = true;
    bool clipped = false;
};

struct BandSnapshot {
    float bin_hz = 0.f;
    std::uint32_t bin_count = 0;
    float f0_hz = 0.f;
    std::array<float, k_max_fft_bins> amplitude_dbfs{};
    std::array<float, k_max_fft_bins> peak_hold_dbfs{};
};

struct Snapshot {
    std::uint64_t generation = 0;
    std::uint64_t sample_index = 0;
    Metrics metrics;
    std::array<BandSnapshot, static_cast<std::size_t>(SpectrumBand::Count)> bands{};
    std::array<Peak, k_max_spectral_peaks> peaks{};
    std::uint32_t peak_count = 0;
};

class Analyzer {
public:
    explicit Analyzer(const Config& cfg);
    ~Analyzer();

    void reset();

    void process(const std::int16_t* pcm, std::size_t frames, std::uint64_t first_sample_index);

    void set_resolution(Resolution resolution);
    void set_reference_rpm(float rpm);
    void set_preferred_harmonic_order(int order);
    void clear_reference_rpm();
    void set_peak_hold(bool enabled);
    void reset_peak_hold();

    bool read_snapshot(Snapshot& out) const;

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
    mutable std::mutex impl_mu_;
    mutable std::mutex snap_mu_;
    Snapshot published_{};
    std::atomic<std::uint64_t> generation_{0};
};

} // namespace pm::audio::analysis
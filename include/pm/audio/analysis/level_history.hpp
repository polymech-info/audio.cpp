#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace pm::audio::analysis::visual {

inline constexpr std::uint32_t k_level_history_default_sec = 120;
inline constexpr std::uint32_t k_level_history_max_sec = 300;
inline constexpr float k_level_envelope_hz = 30.f;
inline constexpr std::size_t k_level_envelope_max_columns = 2048;

/// Normalized linear amplitude in [-1, 1] (int16 / 32768).
struct LevelEnvelopeColumn {
    float min_lin = 0.f;
    float max_lin = 0.f;
};

/// Rolling mono PCM ring + decimated min/max buckets for long live level/waveform panning.
class LevelHistory {
public:
    LevelHistory() = default;
    LevelHistory(std::uint32_t sample_rate, std::uint32_t pcm_capacity_sec);

    void configure(std::uint32_t sample_rate, std::uint32_t pcm_capacity_sec) noexcept;
    void reset() noexcept;

    void push_pcm(const std::int16_t* pcm, std::size_t frames, std::uint64_t first_sample_index) noexcept;

    std::uint32_t sample_rate() const noexcept { return sample_rate_; }
    std::uint32_t capacity_seconds() const noexcept { return capacity_sec_; }
    float envelope_hz() const noexcept { return envelope_hz_; }

    std::uint64_t end_sample_index() const noexcept { return end_sample_; }
    std::uint64_t oldest_sample_index() const noexcept;

    /// [view_start, view_end) in absolute sample indices; writes up to [max_columns] buckets.
    std::size_t fill_envelope(std::uint64_t view_start, std::uint64_t view_end,
                              std::size_t max_columns, LevelEnvelopeColumn* out) const noexcept;

private:
    void ensure_storage() noexcept;
    void commit_open_bucket() noexcept;
    void scan_pcm_range(std::uint64_t start, std::uint64_t end, float& min_out,
                        float& max_out) const noexcept;
    void scan_envelope_range(std::uint64_t start, std::uint64_t end, float& min_out,
                             float& max_out) const noexcept;
    bool read_pcm_lin(std::uint64_t abs_sample, float& out) const noexcept;

    std::uint32_t sample_rate_ = 48000;
    std::uint32_t capacity_sec_ = k_level_history_default_sec;
    float envelope_hz_ = k_level_envelope_hz;
    std::uint32_t bucket_samples_ = 1600;

    std::vector<std::int16_t> pcm_;
    std::uint64_t pcm_cap_ = 0;
    std::uint64_t pcm_write_ = 0;
    std::uint64_t pcm_filled_ = 0;

    std::vector<LevelEnvelopeColumn> env_;
    std::uint64_t env_cap_ = 0;
    std::uint64_t env_write_ = 0;
    std::uint64_t env_filled_ = 0;

    std::uint64_t end_sample_ = 0;

    bool bucket_open_ = false;
    std::uint64_t bucket_start_ = 0;
    float bucket_min_ = 0.f;
    float bucket_max_ = 0.f;
};

} // namespace pm::audio::analysis::visual
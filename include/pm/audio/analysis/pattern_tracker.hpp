#pragma once

#include "pm/audio/analysis/limits.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <vector>

namespace pm::audio::analysis {

constexpr std::size_t k_max_patterns = 32;
constexpr float k_pattern_observation_sec = 30.f;

enum class PatternKind : std::uint8_t {
    Tone = 0,
    ImpulseTrain = 1,
    Modulation = 2,
};

struct Pattern {
    std::uint64_t id = 0;
    PatternKind kind = PatternKind::Tone;

    std::uint64_t first_sample = 0;
    std::uint64_t last_sample = 0;

    float carrier_hz = 0.f;
    float repetition_hz = 0.f;

    float frequency_std_hz = 0.f;
    float period_ms = 0.f;
    float jitter_ms = 0.f;
    float jitter_pct = 0.f;

    float rms_dbfs = 0.f;
    float snr_db = 0.f;
    float presence_ratio = 0.f;

    float confidence = 0.f;
    float shaft_order = 0.f;

    std::uint32_t event_count = 0;

    bool stable = false;
    bool pinned = false;
};

struct PatternSnapshot {
    std::uint64_t generation = 0;
    std::uint64_t sample_index = 0;
    float observation_sec = k_pattern_observation_sec;
    std::uint32_t count = 0;
    std::array<Pattern, k_max_patterns> patterns{};
};

class PatternTracker {
public:
    void reset();

    void set_shaft_hz(float hz) { shaft_hz_ = hz; }

    void set_limits(const AnalysisLimits& limits);

    void process_pcm(const std::int16_t* pcm, std::size_t frames, std::uint64_t first_sample_index);

    void process_spectrum(const float* spec, std::uint32_t bin_count, float bin_hz,
                          std::uint64_t sample_index);

    void set_pinned(std::uint64_t id, bool pinned);

    PatternSnapshot snapshot() const;

private:
    struct ToneSlot {
        bool active = false;
        std::uint64_t id = 0;
        float hz = 0.f;
        float hz_var = 0.f;
        float db = 0.f;
        std::uint32_t hits = 0;
        std::uint32_t frames_seen = 0;
        std::uint64_t first_sample = 0;
        std::uint64_t last_sample = 0;
    };

    void publish_patterns();
    void update_tone_tracks(const float* spec, std::uint32_t bin_count, float bin_hz,
                            std::uint64_t sample_index);
    void update_impulse_train(std::uint64_t sample_index);
    float parabolic_hz(const float* spec, std::uint32_t k, float bin_hz) const;

    std::array<ToneSlot, 16> tones_{};
    std::uint64_t next_id_ = 1;
    std::uint64_t snap_generation_ = 0;
    std::uint64_t sample_index_ = 0;

    float shaft_hz_ = 0.f;
    AnalysisLimits limits_{};
    float band_noise_dbfs_ = -70.f;
    PatternSnapshot published_{};

    /* Envelope path @ 2 kHz */
    static constexpr float k_env_rate = 2000.f;
    static constexpr std::size_t k_decim = 24;
    std::size_t decim_phase_ = 0;
    float decim_sum_ = 0.f;
    float env_lp_ = 0.f;
    float env_prev_ = 0.f;
    const float env_alpha_ = 0.04f;
    const float onset_ratio_ = 1.15f;
    float env_floor_ = 0.001f;
    std::deque<std::uint64_t> onsets_;
    std::uint64_t last_onset_sample_ = 0;

    Pattern impulse_candidate_{};
    bool impulse_valid_ = false;
};

} // namespace pm::audio::analysis
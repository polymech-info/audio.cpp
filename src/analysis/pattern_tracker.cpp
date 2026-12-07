#include "pm/audio/analysis/pattern_tracker.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>

namespace pm::audio::analysis {
namespace {

constexpr float k_eps = 1.e-12f;
constexpr std::uint32_t k_min_tone_frames = 15;
constexpr float k_tone_hz_gate = 40.f;
constexpr float k_max_tone_hz = 12000.f;
constexpr std::size_t k_min_onsets = 8;

float hz_match_tol(float hz)
{
    return std::max(1.5f, hz * 0.012f);
}

} // namespace

void PatternTracker::set_limits(const AnalysisLimits& limits)
{
    limits_ = limits;
}

void PatternTracker::reset()
{
    tones_ = {};
    next_id_ = 1;
    snap_generation_ = 0;
    sample_index_ = 0;
    published_ = {};
    decim_phase_ = 0;
    decim_sum_ = 0.f;
    env_lp_ = 0.f;
    env_prev_ = 0.f;
    onsets_.clear();
    last_onset_sample_ = 0;
    impulse_valid_ = false;
    impulse_candidate_ = {};
}

void PatternTracker::set_pinned(const std::uint64_t id, const bool pinned)
{
    for (auto& p : published_.patterns) {
        if (p.id == id) {
            p.pinned = pinned;
            break;
        }
    }
    for (auto& slot : tones_) {
        if (slot.id == id)
            break;
    }
}

PatternSnapshot PatternTracker::snapshot() const
{
    return published_;
}

float PatternTracker::parabolic_hz(const float* spec, const std::uint32_t k, const float bin_hz) const
{
    if (k < 1 || !spec)
        return static_cast<float>(k) * bin_hz;
    const float denom = spec[k - 1] - 2.f * spec[k] + spec[k + 1];
    float alpha = 0.f;
    if (std::abs(denom) > 1.e-6f)
        alpha = 0.5f * (spec[k - 1] - spec[k + 1]) / denom;
    return (static_cast<float>(k) + alpha) * bin_hz;
}

void PatternTracker::update_tone_tracks(const float* spec, const std::uint32_t bin_count,
                                        const float bin_hz, const std::uint64_t sample_index)
{
    if (!spec || bin_count < 4)
        return;

    struct Cand {
        float hz;
        float db;
    };
    Cand cands[12];
    std::uint32_t cand_n = 0;
    const std::uint32_t k0 = limits_.enabled
                                 ? static_cast<std::uint32_t>(limits_.freq_min_hz / bin_hz)
                                 : 1u;
    const std::uint32_t k1 = limits_.enabled
                                 ? static_cast<std::uint32_t>(limits_.freq_max_hz / bin_hz) + 1u
                                 : bin_count - 1u;
    float pct_noise = -90.f;
    {
        float scratch[512];
        std::uint32_t n = 0;
        for (std::uint32_t k = k0 < 1 ? 1 : k0; k + 1 < bin_count && k <= k1 && n < 512; ++k)
            scratch[n++] = spec[k];
        if (n > 4) {
            std::nth_element(scratch, scratch + n / 5, scratch + n);
            pct_noise = scratch[n / 5];
        }
        band_noise_dbfs_ = 0.92f * band_noise_dbfs_ + 0.08f * pct_noise;
    }
    const float thr = effective_level_threshold_db(limits_, band_noise_dbfs_);
    const float hz_lo = limits_.enabled ? limits_.freq_min_hz : k_tone_hz_gate;
    const float hz_hi = limits_.enabled ? limits_.freq_max_hz : k_max_tone_hz;
    for (std::uint32_t k = 1; k + 1 < bin_count && cand_n < 12; ++k) {
        if (spec[k] < spec[k - 1] || spec[k] < spec[k + 1])
            continue;
        const float hz = parabolic_hz(spec, k, bin_hz);
        if (hz < hz_lo || hz > hz_hi)
            continue;
        if (!carrier_hz_allowed(limits_, hz))
            continue;
        if (spec[k] < thr)
            continue;
        if (limits_.enabled && limits_.use_level_max && spec[k] > limits_.level_max_dbfs)
            continue;
        const float snr = spec[k] - band_noise_dbfs_;
        if (limits_.enabled && snr < limits_.snr_min_db)
            continue;
        cands[cand_n++] = {hz, spec[k]};
    }
    std::sort(cands, cands + cand_n, [](const Cand& a, const Cand& b) { return a.db > b.db; });

    std::array<bool, 16> slot_hit{};
    for (std::uint32_t i = 0; i < cand_n; ++i) {
        int best = -1;
        float best_d = 1.e9f;
        for (std::size_t t = 0; t < tones_.size(); ++t) {
            if (!tones_[t].active)
                continue;
            const float d = std::abs(cands[i].hz - tones_[t].hz);
            if (d < hz_match_tol(cands[i].hz) && d < best_d) {
                best_d = d;
                best = static_cast<int>(t);
            }
        }
        if (best < 0) {
            for (std::size_t t = 0; t < tones_.size(); ++t) {
                if (!tones_[t].active) {
                    auto& s = tones_[t];
                    s.active = true;
                    s.id = next_id_++;
                    s.hz = cands[i].hz;
                    s.hz_var = 0.f;
                    s.db = cands[i].db;
                    s.hits = 1;
                    s.frames_seen = 1;
                    s.first_sample = sample_index;
                    s.last_sample = sample_index;
                    slot_hit[t] = true;
                    best = static_cast<int>(t);
                    break;
                }
            }
        }
        if (best >= 0) {
            auto& s = tones_[best];
            slot_hit[static_cast<std::size_t>(best)] = true;
            ++s.frames_seen;
            ++s.hits;
            const float delta = cands[i].hz - s.hz;
            s.hz += delta * 0.2f;
            s.hz_var = 0.9f * s.hz_var + 0.1f * delta * delta;
            s.db = 0.85f * s.db + 0.15f * cands[i].db;
            s.last_sample = sample_index;
        }
    }

    for (std::size_t t = 0; t < tones_.size(); ++t) {
        if (!tones_[t].active)
            continue;
        if (!slot_hit[t]) {
            if (tones_[t].frames_seen > 0)
                --tones_[t].frames_seen;
            if (tones_[t].frames_seen == 0)
                tones_[t].active = false;
        }
    }

}

void PatternTracker::update_impulse_train(const std::uint64_t sample_index)
{
    impulse_valid_ = false;
    if (onsets_.size() < k_min_onsets)
        return;

    std::vector<float> intervals;
    intervals.reserve(onsets_.size());
    for (std::size_t i = 1; i < onsets_.size(); ++i) {
        const float dt =
            static_cast<float>(onsets_[i] - onsets_[i - 1]) / 48000.f;
        if (dt > 0.002f && dt < 5.f)
            intervals.push_back(dt);
    }
    if (intervals.size() < k_min_onsets - 1)
        return;

    std::sort(intervals.begin(), intervals.end());
    const float median = intervals[intervals.size() / 2];
    float sum = 0.f;
    float sum_sq = 0.f;
    for (float v : intervals) {
        sum += v;
        sum_sq += v * v;
    }
    const float mean = sum / static_cast<float>(intervals.size());
    const float var = sum_sq / static_cast<float>(intervals.size()) - mean * mean;
    const float sigma = var > 0.f ? std::sqrt(var) : 0.f;
    const float jitter_pct = mean > k_eps ? (sigma / mean) * 100.f : 1000.f;

    const float rep_hz = 1.f / median;
    if (!repetition_hz_allowed(limits_, rep_hz))
        return;
    if (limits_.enabled && jitter_pct > limits_.max_jitter_pct)
        return;
    if (intervals.size() + 1 < limits_.min_cycles)
        return;

    impulse_candidate_ = {};
    impulse_candidate_.id = 900001;
    impulse_candidate_.kind = PatternKind::ImpulseTrain;
    impulse_candidate_.first_sample = onsets_.front();
    impulse_candidate_.last_sample = sample_index;
    impulse_candidate_.repetition_hz = 1.f / median;
    impulse_candidate_.period_ms = median * 1000.f;
    impulse_candidate_.jitter_ms = sigma * 1000.f;
    impulse_candidate_.jitter_pct = jitter_pct;
    impulse_candidate_.event_count = static_cast<std::uint32_t>(onsets_.size());
    impulse_candidate_.presence_ratio =
        std::min(1.f, static_cast<float>(intervals.size()) / 40.f);
    impulse_candidate_.confidence = std::max(0.f, 1.f - jitter_pct / 20.f);
    impulse_candidate_.stable =
        jitter_pct < limits_.max_jitter_pct * 0.5f && intervals.size() + 1 >= limits_.min_cycles;
    impulse_candidate_.carrier_hz = impulse_candidate_.repetition_hz;
    impulse_candidate_.rms_dbfs = 20.f * std::log10(std::max(env_lp_, k_eps));
    impulse_valid_ = impulse_candidate_.stable;
}

void PatternTracker::publish_patterns()
{
    std::uint32_t out = 0;
    const std::uint64_t window_samples =
        static_cast<std::uint64_t>(k_pattern_observation_sec * 48000.f);

    const std::uint32_t min_tone_frames =
        limits_.enabled
            ? std::max(k_min_tone_frames,
                       static_cast<std::uint32_t>(limits_.min_duration_sec * 50.f))
            : k_min_tone_frames;

    for (const auto& slot : tones_) {
        if (!slot.active || slot.hits < min_tone_frames || out >= k_max_patterns)
            continue;
        if (sample_index_ > slot.last_sample + window_samples)
            continue;
        Pattern p{};
        p.id = slot.id;
        p.kind = PatternKind::Tone;
        p.first_sample = slot.first_sample;
        p.last_sample = slot.last_sample;
        p.carrier_hz = slot.hz;
        p.repetition_hz = 0.f;
        p.frequency_std_hz = std::sqrt(std::max(slot.hz_var, 0.f));
        p.rms_dbfs = slot.db;
        p.snr_db = slot.db + 60.f;
        p.presence_ratio =
            static_cast<float>(slot.hits) / static_cast<float>(slot.hits + 4);
        p.event_count = slot.hits;
        const float rel_std = slot.hz > k_eps ? p.frequency_std_hz / slot.hz : 1.f;
        p.confidence = std::max(0.f, 1.f - rel_std * 50.f) * p.presence_ratio;
        p.stable = slot.hits >= min_tone_frames && rel_std < 0.005f;
        if (limits_.enabled && p.presence_ratio < limits_.min_presence_ratio)
            continue;
        if (limits_.enabled &&
            std::sqrt(std::max(slot.hz_var, 0.f)) > limits_.max_drift_hz_sec * 0.05f)
            p.stable = false;
        if (limits_.stable_only && !p.stable)
            continue;
        if (shaft_hz_ > 0.5f)
            p.shaft_order = slot.hz / shaft_hz_;
        published_.patterns[out++] = p;
    }

    if (impulse_valid_ && out < k_max_patterns) {
        if (!limits_.stable_only || impulse_candidate_.stable)
            published_.patterns[out++] = impulse_candidate_;
    }

    published_.count = out;
    published_.sample_index = sample_index_;
    published_.observation_sec = k_pattern_observation_sec;
    ++snap_generation_;
    published_.generation = snap_generation_;
}

void PatternTracker::process_pcm(const std::int16_t* pcm, const std::size_t frames,
                                 const std::uint64_t first_sample_index)
{
    if (!pcm || frames == 0)
        return;
    sample_index_ = first_sample_index + frames;

    const std::uint64_t window_samples =
        static_cast<std::uint64_t>(k_pattern_observation_sec * 48000.f);
    while (!onsets_.empty() && sample_index_ - onsets_.front() > window_samples)
        onsets_.pop_front();

    for (std::size_t i = 0; i < frames; ++i) {
        decim_sum_ += static_cast<float>(pcm[i]) / 32768.f;
        if (++decim_phase_ < k_decim)
            continue;
        decim_phase_ = 0;
        const float x = decim_sum_ / static_cast<float>(k_decim);
        decim_sum_ = 0.f;
        const float ax = std::fabs(x);
        env_lp_ += env_alpha_ * (ax - env_lp_);
        if (env_lp_ > env_floor_)
            env_floor_ = 0.9995f * env_floor_ + 0.0005f * env_lp_;

        const std::uint64_t idx = first_sample_index + i;
        if (env_lp_ > env_prev_ * onset_ratio_ && env_lp_ > env_floor_ * 2.5f &&
            (idx - last_onset_sample_) > static_cast<std::uint64_t>(0.02f * 48000.f)) {
            onsets_.push_back(idx);
            last_onset_sample_ = idx;
            while (onsets_.size() > 512)
                onsets_.pop_front();
        }
        env_prev_ = env_lp_;
    }

    update_impulse_train(sample_index_);
}

void PatternTracker::process_spectrum(const float* spec, const std::uint32_t bin_count,
                                      const float bin_hz, const std::uint64_t sample_index)
{
    sample_index_ = sample_index;
    update_tone_tracks(spec, bin_count, bin_hz, sample_index);
    publish_patterns();
}

} // namespace pm::audio::analysis
#include "pm/audio/analysis/level_history.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

namespace pm::audio::analysis::visual {
namespace {

constexpr float k_int16_scale = 1.f / 32768.f;

inline float clamp_lin(float v) noexcept
{
    if (v > 1.f)
        return 1.f;
    if (v < -1.f)
        return -1.f;
    return v;
}

} // namespace

LevelHistory::LevelHistory(std::uint32_t sample_rate, std::uint32_t pcm_capacity_sec)
{
    configure(sample_rate, pcm_capacity_sec);
}

void LevelHistory::configure(std::uint32_t sample_rate, std::uint32_t pcm_capacity_sec) noexcept
{
    sample_rate_ = sample_rate > 0 ? sample_rate : 48000;
    const std::uint32_t sec = std::clamp(
        pcm_capacity_sec, 1u, k_level_history_max_sec);
    capacity_sec_ = sec;
    envelope_hz_ = k_level_envelope_hz;
    bucket_samples_ = std::max<std::uint32_t>(
        1u, static_cast<std::uint32_t>(std::lround(sample_rate_ / envelope_hz_)));
    ensure_storage();
    reset();
}

void LevelHistory::ensure_storage() noexcept
{
    pcm_cap_ = static_cast<std::uint64_t>(sample_rate_) * capacity_sec_;
    env_cap_ = static_cast<std::uint64_t>(capacity_sec_ * envelope_hz_ + 0.5f);
    if (pcm_cap_ < 1)
        pcm_cap_ = 1;
    if (env_cap_ < 1)
        env_cap_ = 1;
    pcm_.assign(static_cast<std::size_t>(pcm_cap_), 0);
    env_.assign(static_cast<std::size_t>(env_cap_), LevelEnvelopeColumn{});
}

void LevelHistory::reset() noexcept
{
    pcm_write_ = 0;
    pcm_filled_ = 0;
    env_write_ = 0;
    env_filled_ = 0;
    end_sample_ = 0;
    bucket_open_ = false;
    bucket_start_ = 0;
    bucket_min_ = 0.f;
    bucket_max_ = 0.f;
}

std::uint64_t LevelHistory::oldest_sample_index() const noexcept
{
    if (pcm_filled_ == 0)
        return end_sample_;
    if (pcm_filled_ >= pcm_cap_)
        return end_sample_ > pcm_cap_ ? end_sample_ - pcm_cap_ : 0;
    return end_sample_ > pcm_filled_ ? end_sample_ - pcm_filled_ : 0;
}

void LevelHistory::commit_open_bucket() noexcept
{
    if (!bucket_open_ || env_cap_ == 0)
        return;
    env_[static_cast<std::size_t>(env_write_)] = {bucket_min_, bucket_max_};
    env_write_ = (env_write_ + 1) % env_cap_;
    if (env_filled_ < env_cap_)
        ++env_filled_;
    bucket_open_ = false;
}

void LevelHistory::push_pcm(const std::int16_t* pcm, std::size_t frames,
                            std::uint64_t first_sample_index) noexcept
{
    if (!pcm || frames == 0 || pcm_cap_ == 0)
        return;

    for (std::size_t i = 0; i < frames; ++i) {
        const std::int16_t sample = pcm[i];
        const float lin = clamp_lin(static_cast<float>(sample) * k_int16_scale);
        const std::uint64_t abs = first_sample_index + i;

        pcm_[static_cast<std::size_t>(pcm_write_)] = sample;
        pcm_write_ = (pcm_write_ + 1) % pcm_cap_;
        if (pcm_filled_ < pcm_cap_)
            ++pcm_filled_;

        const std::uint64_t bucket_ix = bucket_samples_ > 0 ? abs / bucket_samples_ : abs;
        const std::uint64_t bucket_start = bucket_ix * bucket_samples_;
        if (!bucket_open_) {
            bucket_open_ = true;
            bucket_start_ = bucket_start;
            bucket_min_ = lin;
            bucket_max_ = lin;
        } else if (bucket_start != bucket_start_) {
            commit_open_bucket();
            bucket_open_ = true;
            bucket_start_ = bucket_start;
            bucket_min_ = lin;
            bucket_max_ = lin;
        } else {
            if (lin < bucket_min_)
                bucket_min_ = lin;
            if (lin > bucket_max_)
                bucket_max_ = lin;
        }
    }

    end_sample_ = first_sample_index + frames;
}

bool LevelHistory::read_pcm_lin(std::uint64_t abs_sample, float& out) const noexcept
{
    const std::uint64_t oldest = oldest_sample_index();
    if (abs_sample < oldest || abs_sample >= end_sample_ || pcm_filled_ == 0)
        return false;
    const std::uint64_t rel = abs_sample - oldest;
    if (rel >= pcm_filled_)
        return false;
    const std::uint64_t base =
        (pcm_write_ + pcm_cap_ - pcm_filled_) % pcm_cap_;
    const std::uint64_t pos = (base + rel) % pcm_cap_;
    out = clamp_lin(static_cast<float>(pcm_[static_cast<std::size_t>(pos)]) * k_int16_scale);
    return true;
}

void LevelHistory::scan_pcm_range(std::uint64_t start, std::uint64_t end, float& min_out,
                                  float& max_out) const noexcept
{
    min_out = std::numeric_limits<float>::max();
    max_out = std::numeric_limits<float>::lowest();
    if (end <= start)
        return;
    bool any = false;
    const std::uint64_t limit = std::min(end, end_sample_);
    for (std::uint64_t s = start; s < limit; ++s) {
        float lin = 0.f;
        if (!read_pcm_lin(s, lin))
            continue;
        any = true;
        if (lin < min_out)
            min_out = lin;
        if (lin > max_out)
            max_out = lin;
    }
    if (!any) {
        min_out = 0.f;
        max_out = 0.f;
    }
}

void LevelHistory::scan_envelope_range(std::uint64_t start, std::uint64_t end, float& min_out,
                                       float& max_out) const noexcept
{
    min_out = std::numeric_limits<float>::max();
    max_out = std::numeric_limits<float>::lowest();
    if (end <= start || env_filled_ == 0 || bucket_samples_ == 0)
        return;

    const std::uint64_t oldest = oldest_sample_index();
    const std::uint64_t env_oldest_bucket = oldest / bucket_samples_;
    const std::uint64_t start_bucket = start / bucket_samples_;
    const std::uint64_t end_bucket = (end - 1) / bucket_samples_;

    bool any = false;
    for (std::uint64_t b = start_bucket; b <= end_bucket; ++b) {
        if (b < env_oldest_bucket)
            continue;
        const std::uint64_t rel_bucket = b - env_oldest_bucket;
        if (rel_bucket >= env_filled_)
            continue;
        const std::uint64_t base =
            (env_write_ + env_cap_ - env_filled_) % env_cap_;
        const std::uint64_t pos = (base + rel_bucket) % env_cap_;
        const auto& col = env_[static_cast<std::size_t>(pos)];
        any = true;
        if (col.min_lin < min_out)
            min_out = col.min_lin;
        if (col.max_lin > max_out)
            max_out = col.max_lin;
    }
    if (!any) {
        scan_pcm_range(start, end, min_out, max_out);
        return;
    }
    if (min_out > max_out) {
        min_out = 0.f;
        max_out = 0.f;
    }
}

std::size_t LevelHistory::fill_envelope(std::uint64_t view_start, std::uint64_t view_end,
                                        std::size_t max_columns,
                                        LevelEnvelopeColumn* out) const noexcept
{
    if (!out || max_columns == 0 || view_end <= view_start)
        return 0;

    const std::uint64_t oldest = oldest_sample_index();
    if (view_start < oldest)
        view_start = oldest;
    if (view_end > end_sample_)
        view_end = end_sample_;
    if (view_end <= view_start)
        return 0;

    const std::uint64_t span = view_end - view_start;
    const std::size_t cols = std::min(max_columns, k_level_envelope_max_columns);
  if (cols == 0)
      return 0;

    const std::uint64_t samples_per_col =
        std::max<std::uint64_t>(1, span / static_cast<std::uint64_t>(cols));
    const bool prefer_pcm = samples_per_col <= 2048 && pcm_filled_ > 0;

    for (std::size_t c = 0; c < cols; ++c) {
        const std::uint64_t a =
            view_start + (span * static_cast<std::uint64_t>(c)) / cols;
        const std::uint64_t b =
            view_start + (span * static_cast<std::uint64_t>(c + 1)) / cols;
        const std::uint64_t col_end = b > a ? b : a + 1;
        float mn = 0.f;
        float mx = 0.f;
        if (prefer_pcm)
            scan_pcm_range(a, col_end, mn, mx);
        else
            scan_envelope_range(a, col_end, mn, mx);
        out[c] = {mn, mx};
    }
    return cols;
}

} // namespace pm::audio::analysis::visual
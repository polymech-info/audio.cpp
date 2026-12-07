#include "pm/audio/analysis/visual.hpp"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

namespace pm::audio::analysis::visual {

namespace {

float clamp01(float t) noexcept
{
    if (t < 0.f)
        return 0.f;
    if (t > 1.f)
        return 1.f;
    return t;
}

Rgba8 lerp_rgb(std::uint8_t r0, std::uint8_t g0, std::uint8_t b0, std::uint8_t r1, std::uint8_t g1,
               std::uint8_t b1, float t) noexcept
{
    t = clamp01(t);
    return Rgba8{static_cast<std::uint8_t>(r0 + (r1 - r0) * t),
                 static_cast<std::uint8_t>(g0 + (g1 - g0) * t),
                 static_cast<std::uint8_t>(b0 + (b1 - b0) * t), 255};
}

} // namespace

float db_to_heat(float db, float db0, float db1) noexcept
{
    if (db1 <= db0)
        return 0.f;
    return clamp01((db - db0) / (db1 - db0));
}

Rgba8 heat_color(float u) noexcept
{
    u = clamp01(u);
    if (u < 0.33f)
        return lerp_rgb(0x08, 0x0c, 0x20, 0x00, 0x78, 0xc8, u / 0.33f);
    if (u < 0.66f)
        return lerp_rgb(0x00, 0x78, 0xc8, 0xf0, 0xc8, 0x28, (u - 0.33f) / 0.33f);
    return lerp_rgb(0xf0, 0xc8, 0x28, 0xff, 0x50, 0x28, (u - 0.66f) / 0.34f);
}

SpectrumBand spectrum_display_band(float plot_hz_max, bool warming_up) noexcept
{
    if (warming_up)
        return SpectrumBand::FullBandwidth;
    if (plot_hz_max <= 2000.f)
        return SpectrumBand::LowFrequency;
    return SpectrumBand::FullBandwidth;
}

float hz_to_fraction(float hz, const FreqSpan& span) noexcept
{
    const float w = span.hz_max - span.hz_min;
    if (w <= 0.f)
        return 0.f;
    return clamp01((hz - span.hz_min) / w);
}

float fraction_to_hz(float t, const FreqSpan& span) noexcept
{
    return span.hz_min + clamp01(t) * (span.hz_max - span.hz_min);
}

float hz_to_x(float hz, const FreqSpan& span, float plot_x, float plot_w) noexcept
{
    return plot_x + hz_to_fraction(hz, span) * plot_w;
}

float x_to_hz(float x, const FreqSpan& span, float plot_x, float plot_w) noexcept
{
    if (plot_w < 1.f)
        return span.hz_min;
    return fraction_to_hz((x - plot_x) / plot_w, span);
}

float db_to_fraction(float db, const DbSpan& span) noexcept
{
    const float h = span.db_max - span.db_min;
    if (h <= 0.f)
        return 0.f;
    return clamp01((db - span.db_min) / h);
}

float fraction_to_db(float t, const DbSpan& span) noexcept
{
    return span.db_min + clamp01(t) * (span.db_max - span.db_min);
}

float max_db_in_freq_cell(const float* bins, std::uint32_t bin_count, float bin_hz, float cf0,
                          float cf1) noexcept
{
    if (!bins || bin_count < 4 || bin_hz <= 0.f)
        return -120.f;
    const auto b0 = static_cast<std::uint32_t>(cf0 / bin_hz);
    auto b1 = static_cast<std::uint32_t>(cf1 / bin_hz) + 1u;
    if (b0 >= bin_count)
        return -120.f;
    if (b1 > bin_count)
        b1 = bin_count;
    float mx = -std::numeric_limits<float>::infinity();
    for (std::uint32_t b = b0; b < b1; ++b) {
        if (bins[b] > mx)
            mx = bins[b];
    }
    return std::isfinite(mx) ? mx : -120.f;
}

void smooth_spectrum_bins(float* vis, const float* src, std::uint32_t bin_count, float smooth_01,
                          bool& vis_ready) noexcept
{
    if (!vis || !src || bin_count == 0)
        return;
    if (smooth_01 <= 0.001f) {
        std::memcpy(vis, src, sizeof(float) * bin_count);
        vis_ready = true;
        return;
    }
    const float keep = smooth_01 * 0.95f;
    const float blend = 1.f - keep;
    if (!vis_ready) {
        std::memcpy(vis, src, sizeof(float) * bin_count);
        vis_ready = true;
        return;
    }
    for (std::uint32_t i = 0; i < bin_count; ++i)
        vis[i] = vis[i] * keep + src[i] * blend;
}

void reset(PeakSessionStats& stats) noexcept
{
    stats = {};
}

PeakFrameStats frame_stats(const Peak* peaks, std::uint32_t peak_count, const FreqSpan& span,
                           const float* spectrum_bins, std::uint32_t bin_count,
                           float bin_hz) noexcept
{
    PeakFrameStats out{};
    float fsum = 0.f;
    float dsum = 0.f;
    std::uint32_t n = 0;

    if (peaks) {
        for (std::uint32_t i = 0; i < peak_count; ++i) {
            const float hz = peaks[i].hz;
            if (hz < span.hz_min || hz > span.hz_max)
                continue;
            const float db = peaks[i].dbfs;
            if (n == 0) {
                out.freq_hz_max = out.freq_hz_min = hz;
                out.peak_db_max = out.peak_db_min = db;
            } else {
                out.freq_hz_max = std::max(out.freq_hz_max, hz);
                out.freq_hz_min = std::min(out.freq_hz_min, hz);
                out.peak_db_max = std::max(out.peak_db_max, db);
                out.peak_db_min = std::min(out.peak_db_min, db);
            }
            fsum += hz;
            dsum += db;
            ++n;
        }
    }

    if (n == 0 && spectrum_bins && bin_count >= 4 && bin_hz > 0.f) {
        const float db = max_db_in_freq_cell(spectrum_bins, bin_count, bin_hz, span.hz_min,
                                             span.hz_max);
        if (db > -119.f) {
            const auto b0 = static_cast<std::uint32_t>(span.hz_min / bin_hz);
            const auto b1 =
                std::min(bin_count, static_cast<std::uint32_t>(span.hz_max / bin_hz) + 1u);
            std::uint32_t best_b = b0;
            float best_db = spectrum_bins[b0 < bin_count ? b0 : 0];
            for (std::uint32_t b = b0; b < b1; ++b) {
                if (spectrum_bins[b] > best_db) {
                    best_db = spectrum_bins[b];
                    best_b = b;
                }
            }
            const float best_hz = static_cast<float>(best_b) * bin_hz;
            out.freq_hz_max = out.freq_hz_min = out.freq_hz_mean = best_hz;
            out.peak_db_max = out.peak_db_min = out.peak_db_mean = best_db;
            out.peak_count = 1;
            return out;
        }
    }

    out.peak_count = n;
    if (n > 0) {
        const float inv = 1.f / static_cast<float>(n);
        out.freq_hz_mean = fsum * inv;
        out.peak_db_mean = dsum * inv;
    }
    return out;
}

void push_session(PeakSessionStats& session, const PeakFrameStats& frame) noexcept
{
    if (frame.peak_count == 0)
        return;
    if (!session.primed) {
        session.freq_hz_max = frame.freq_hz_max;
        session.freq_hz_min = frame.freq_hz_min;
        session.freq_hz_mean = frame.freq_hz_mean;
        session.freq_hz_avg = frame.freq_hz_mean;
        session.peak_db_max = frame.peak_db_max;
        session.peak_db_min = frame.peak_db_min;
        session.peak_db_mean = frame.peak_db_mean;
        session.peak_db_avg = frame.peak_db_mean;
        session.primed = true;
        return;
    }
    session.freq_hz_max = std::max(session.freq_hz_max, frame.freq_hz_max);
    session.freq_hz_min = std::min(session.freq_hz_min, frame.freq_hz_min);
    session.peak_db_max = std::max(session.peak_db_max, frame.peak_db_max);
    session.peak_db_min = std::min(session.peak_db_min, frame.peak_db_min);
    session.freq_hz_mean = frame.freq_hz_mean;
    session.peak_db_mean = frame.peak_db_mean;
    session.freq_hz_avg = 0.9f * session.freq_hz_avg + 0.1f * frame.freq_hz_mean;
    session.peak_db_avg = 0.9f * session.peak_db_avg + 0.1f * frame.peak_db_mean;
}

WaterfallGrid::WaterfallGrid(std::size_t cols, std::size_t rows)
    : cols_(cols ? cols : k_waterfall_cols_default)
    , rows_(rows ? rows : k_waterfall_rows_default)
{
    data_ = new float[cols_ * rows_]{};
}

void WaterfallGrid::reset() noexcept
{
    rows_pushed_ = 0;
    write_row_ = 0;
    if (data_)
        std::memset(data_, 0, sizeof(float) * cols_ * rows_);
}

void WaterfallGrid::push_row(const float* spectrum_bins, std::uint32_t bin_count, float bin_hz,
                             const FreqSpan& freq, const DbSpan& db) noexcept
{
    if (!data_ || !spectrum_bins || bin_count < 4)
        return;
    float* row = data_ + write_row_ * cols_;
    for (std::size_t c = 0; c < cols_; ++c) {
        const float cf0 =
            freq.hz_min + (freq.hz_max - freq.hz_min) * static_cast<float>(c) /
                              static_cast<float>(cols_);
        const float cf1 =
            freq.hz_min + (freq.hz_max - freq.hz_min) * static_cast<float>(c + 1) /
                              static_cast<float>(cols_);
        const float cell_db = max_db_in_freq_cell(spectrum_bins, bin_count, bin_hz, cf0, cf1);
        row[c] = db_to_heat(cell_db, db.db_min, db.db_max);
    }
    write_row_ = (write_row_ + 1) % rows_;
    if (rows_pushed_ < rows_)
        ++rows_pushed_;
}

const float* WaterfallGrid::row(std::size_t age) const noexcept
{
    if (!data_ || rows_pushed_ == 0 || age >= rows_pushed_)
        return nullptr;
    const std::size_t idx = (latest_row() + rows_ - age) % rows_;
    return data_ + idx * cols_;
}

std::size_t WaterfallGrid::latest_row() const noexcept
{
    if (rows_pushed_ == 0)
        return 0;
    return (write_row_ + rows_ - 1) % rows_;
}

WaterfallGrid::~WaterfallGrid()
{
    delete[] data_;
    data_ = nullptr;
}

} // namespace pm::audio::analysis::visual
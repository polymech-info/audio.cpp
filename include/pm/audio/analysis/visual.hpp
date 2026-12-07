#pragma once

#include "pm/audio/analysis/analyzer.hpp"

#include <cstddef>
#include <cstdint>

namespace pm::audio::analysis::visual {

inline constexpr std::size_t k_waterfall_cols_default = 512;
inline constexpr std::size_t k_waterfall_rows_default = 96;

struct Rgba8 {
    std::uint8_t r = 0;
    std::uint8_t g = 0;
    std::uint8_t b = 0;
    std::uint8_t a = 255;
};

/// Normalized 0..1 heat for waterfall cells (before palette).
float db_to_heat(float db, float db0, float db1) noexcept;

/// Shared spectrogram palette (desktop CUI and Android Canvas both map this).
Rgba8 heat_color(float u) noexcept;

struct FreqSpan {
    float hz_min = 0.f;
    float hz_max = 20000.f;
};

struct DbSpan {
    float db_min = -100.f;
    float db_max = -20.f;
};

/// Which analyzer FFT band to read for a plot zoom (matches voice-recorder).
SpectrumBand spectrum_display_band(float plot_hz_max, bool warming_up) noexcept;

float hz_to_fraction(float hz, const FreqSpan& span) noexcept;
float fraction_to_hz(float t, const FreqSpan& span) noexcept;

float hz_to_x(float hz, const FreqSpan& span, float plot_x, float plot_w) noexcept;
float x_to_hz(float x, const FreqSpan& span, float plot_x, float plot_w) noexcept;

float db_to_fraction(float db, const DbSpan& span) noexcept;
float fraction_to_db(float t, const DbSpan& span) noexcept;

/// Peak dBFS in [cf0, cf1) from an amplitude spectrum.
float max_db_in_freq_cell(const float* bins, std::uint32_t bin_count, float bin_hz, float cf0,
                          float cf1) noexcept;

void smooth_spectrum_bins(float* vis, const float* src, std::uint32_t bin_count, float smooth_01,
                          bool& vis_ready) noexcept;

struct PeakFrameStats {
    float freq_hz_max = 0.f;
    float freq_hz_min = 0.f;
    float freq_hz_mean = 0.f;
    float peak_db_max = -120.f;
    float peak_db_min = -120.f;
    float peak_db_mean = -120.f;
    std::uint32_t peak_count = 0;
};

struct PeakSessionStats {
    float freq_hz_max = 0.f;
    float freq_hz_min = 0.f;
    float freq_hz_mean = 0.f;
    float freq_hz_avg = 0.f;
    float peak_db_max = -120.f;
    float peak_db_min = -120.f;
    float peak_db_mean = -120.f;
    float peak_db_avg = -120.f;
    bool primed = false;
};

void reset(PeakSessionStats& stats) noexcept;

/// Peaks in span, else strongest bin in span.
PeakFrameStats frame_stats(const Peak* peaks, std::uint32_t peak_count, const FreqSpan& span,
                           const float* spectrum_bins, std::uint32_t bin_count,
                           float bin_hz) noexcept;

void push_session(PeakSessionStats& session, const PeakFrameStats& frame) noexcept;

/// Rolling waterfall: each row is [0,1] heat across `cols` frequency cells.
class WaterfallGrid {
public:
    WaterfallGrid(std::size_t cols = k_waterfall_cols_default,
                  std::size_t rows = k_waterfall_rows_default);
    ~WaterfallGrid();

    WaterfallGrid(const WaterfallGrid&) = delete;
    WaterfallGrid& operator=(const WaterfallGrid&) = delete;

    void reset() noexcept;
    void push_row(const float* spectrum_bins, std::uint32_t bin_count, float bin_hz,
                  const FreqSpan& freq, const DbSpan& db) noexcept;

    std::size_t cols() const noexcept { return cols_; }
    std::size_t rows() const noexcept { return rows_; }
    std::size_t rows_pushed() const noexcept { return rows_pushed_; }
    /// Index of the row written last (0 .. rows-1).
    std::size_t latest_row() const noexcept;

    /// Row `age` 0 = newest; returns nullptr if empty.
    const float* row(std::size_t age) const noexcept;

private:
    std::size_t cols_;
    std::size_t rows_;
    std::size_t rows_pushed_ = 0;
    std::size_t write_row_ = 0;
    float* data_ = nullptr;
};

} // namespace pm::audio::analysis::visual
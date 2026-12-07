#include "pm/audio/analysis/analyzer.hpp"

#include "pm/audio/dsp/decimator.hpp"
#include "pm/audio/dsp/spectrum.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <limits>
#include <memory>
#include <stdexcept>
#include <vector>

namespace pm::audio::analysis {
namespace {

constexpr float k_eps = 1.e-12f;

float linear_to_dbfs(float linear)
{
    return 20.f * std::log10(std::max(linear, k_eps));
}

struct LevelMeters {
    float peak_live = 0.f;
    float rms_sq_live = 0.f;
    float session_peak = 0.f;

    static constexpr float k_sample_rate = 48000.f;
    const float peak_decay = std::exp(-1.f / (0.08f * k_sample_rate));
    const float rms_alpha = 1.f - std::exp(-1.f / (0.25f * k_sample_rate));

    void reset()
    {
        peak_live = 0.f;
        rms_sq_live = 0.f;
        session_peak = 0.f;
    }

    void ingest(const std::int16_t* pcm, std::size_t n, Metrics& m)
    {
        bool clipped_block = false;
        for (std::size_t i = 0; i < n; ++i) {
            const float x = static_cast<float>(pcm[i]) / dsp::k_pcm_full_scale;
            const float ax = std::fabs(x);
            peak_live = std::max(ax, peak_live * peak_decay);
            rms_sq_live = (1.f - rms_alpha) * rms_sq_live + rms_alpha * x * x;
            session_peak = std::max(session_peak, ax);
            if (std::abs(pcm[i]) >= 32760)
                clipped_block = true;
        }
        const float rms = std::sqrt(std::max(rms_sq_live, 0.f));
        m.peak_dbfs = linear_to_dbfs(peak_live);
        m.rms_dbfs = linear_to_dbfs(rms);
        if (rms > k_eps)
            m.crest_factor = peak_live / rms;
        m.clipped = clipped_block;
    }
};

struct StreamFft {
    std::size_t fft_size = 0;
    std::size_t hop = 0;
    std::uint32_t rate = 48000;
    dsp::RealSpectrum fft{512};
    std::vector<float> fifo;
    std::size_t fifo_fill = 0;

    explicit StreamFft(std::size_t size, std::size_t hop_samples, std::uint32_t sample_rate)
        : fft_size(size),
          hop(hop_samples),
          rate(sample_rate),
          fft(size),
          fifo(size, 0.f)
    {
    }

    void reset()
    {
        fifo_fill = 0;
        std::fill(fifo.begin(), fifo.end(), 0.f);
    }

    template <typename Fn>
    void emit_frame(Fn&& on_frame)
    {
        std::array<float, k_max_fft_bins> spec{};
        fft.amplitude_dbfs(fifo.data(), spec.data(), spec.size());
        on_frame(spec.data(), fft.bin_count());
        std::memmove(fifo.data(), fifo.data() + hop, (fft_size - hop) * sizeof(float));
        fifo_fill = fft_size - hop;
    }

    template <typename Fn>
    void push_float(const float* samples, std::size_t count, Fn&& on_frame)
    {
        for (std::size_t i = 0; i < count; ++i) {
            fifo[fifo_fill++] = samples[i];
            if (fifo_fill < fft_size)
                continue;
            emit_frame(on_frame);
        }
    }

    template <typename Fn>
    void push_pcm16(const std::int16_t* pcm, std::size_t frames, Fn&& on_frame)
    {
        for (std::size_t i = 0; i < frames; ++i) {
            fifo[fifo_fill++] = static_cast<float>(pcm[i]) / dsp::k_pcm_full_scale;
            if (fifo_fill < fft_size)
                continue;
            emit_frame(on_frame);
        }
    }
};

std::size_t lf_fft_size(Resolution r)
{
    switch (r) {
    case Resolution::Fast: return 2048;
    case Resolution::Normal: return 4096;
    case Resolution::Precision: return 8192;
    }
    return 4096;
}

float bin_hz_tolerance(float hz)
{
    return std::max(0.25f, hz * 0.015f);
}

void find_peaks(const float* spec, std::size_t bins, float bin_hz, std::uint32_t peak_cap,
                std::array<Peak, k_max_spectral_peaks>& out, std::uint32_t& count)
{
    count = 0;
    if (bins < 3)
        return;
    std::vector<Peak> candidates;
    candidates.reserve(64);
    for (std::size_t k = 1; k + 1 < bins; ++k) {
        if (spec[k] < spec[k - 1] || spec[k] < spec[k + 1])
            continue;
        float left_min = spec[k];
        float right_min = spec[k];
        for (std::size_t j = k; j-- > 0;) {
            left_min = std::min(left_min, spec[j]);
            if (spec[j] > spec[k])
                break;
        }
        for (std::size_t j = k + 1; j < bins; ++j) {
            right_min = std::min(right_min, spec[j]);
            if (spec[j] > spec[k])
                break;
        }
        const float prom = spec[k] - std::max(left_min, right_min);
        if (prom < 3.f)
            continue;
        float alpha = 0.f;
        const float denom = spec[k - 1] - 2.f * spec[k] + spec[k + 1];
        if (std::abs(denom) > 1.e-6f)
            alpha = 0.5f * (spec[k - 1] - spec[k + 1]) / denom;
        const float hz = (static_cast<float>(k) + alpha) * bin_hz;
        candidates.push_back(Peak{hz, spec[k], prom});
    }
    std::sort(candidates.begin(), candidates.end(),
              [](const Peak& a, const Peak& b) { return a.dbfs > b.dbfs; });
    const std::uint32_t n =
        static_cast<std::uint32_t>(std::min(candidates.size(), static_cast<std::size_t>(peak_cap)));
    for (std::uint32_t i = 0; i < n; ++i)
        out[i] = candidates[i];
    count = n;
}

RpmEstimate estimate_rpm(const std::array<Peak, k_max_spectral_peaks>& peaks, std::uint32_t peak_count,
                         float min_rpm, float max_rpm, float ref_rpm, int preferred_order)
{
    RpmEstimate rpm;
    if (peak_count == 0)
        return rpm;
    struct Candidate {
        float fundamental_hz = 0;
        float score = 0;
    };
    Candidate best;
    const float min_hz = min_rpm / 60.f;
    const float max_hz = max_rpm / 60.f;
    constexpr int k_orders[] = {1, 2, 3, 4, 5, 6};
    for (std::uint32_t i = 0; i < peak_count && i < 12; ++i) {
        for (int order : k_orders) {
            const float f0 = peaks[i].hz / static_cast<float>(order);
            if (f0 < min_hz || f0 > max_hz)
                continue;
            float score = peaks[i].prominence_db;
            int harmonics = 0;
            std::array<int, 7> matched_order{};
            for (std::uint32_t j = 0; j < peak_count; ++j) {
                if (j == i)
                    continue;
                for (int h = 2; h <= 6; ++h) {
                    if (matched_order[static_cast<std::size_t>(h)] != 0)
                        continue;
                    const float expected = f0 * static_cast<float>(h);
                    if (std::abs(peaks[j].hz - expected) <= bin_hz_tolerance(expected)) {
                        score += peaks[j].prominence_db * 0.35f;
                        matched_order[static_cast<std::size_t>(h)] = 1;
                        ++harmonics;
                    }
                }
            }
            if (ref_rpm > 0.f) {
                const float ref_hz = ref_rpm / 60.f;
                score -= std::abs(f0 - ref_hz) * 0.5f;
            }
            if (preferred_order > 1 && order == preferred_order)
                score += 8.f;
            if (harmonics < 1 && order > 1)
                score *= 0.55f;
            if (harmonics < 2 && order == 1)
                score *= 0.75f;
            if (score > best.score) {
                best.score = score;
                best.fundamental_hz = f0;
            }
        }
    }
    if (best.score < 6.f)
        return rpm;
    rpm.valid = true;
    rpm.fundamental_hz = best.fundamental_hz;
    rpm.rpm = best.fundamental_hz * 60.f;
    rpm.confidence = std::min(1.f, best.score / 30.f);
    rpm.source = RpmSource::Acoustic;
    return rpm;
}

} // namespace

class Analyzer::Impl {
public:
    explicit Impl(const Config& cfg)
        : cfg_(validate_config(cfg)),
          lf_fft_(std::make_unique<StreamFft>(lf_fft_size(cfg_.resolution), 256, 2000)),
          full_fft_(std::make_unique<StreamFft>(4096, 1024, cfg_.sample_rate)),
          decimator_(cfg_.sample_rate, 2000)
    {
        publish_bands_meta();
    }

    static Config validate_config(const Config& cfg)
    {
        if (cfg.sample_rate != 48000 || cfg.channels != 1)
            throw std::invalid_argument("Analyzer: only 48 kHz mono is supported");
        return cfg;
    }

    void reset()
    {
        decimator_.reset();
        decim_chunk_.clear();
        metrics_ = {};
        level_meters_.reset();
        lf_fft_ = std::make_unique<StreamFft>(lf_fft_size(cfg_.resolution), 256, 2000);
        full_fft_ = std::make_unique<StreamFft>(4096, 1024, cfg_.sample_rate);
        lf_spectrum_ready_ = false;
        full_spectrum_ready_ = false;
        have_expected_sample_ = false;
        expected_sample_ = 0;
        snap_ = {};
        publish_bands_meta();
    }

    void set_resolution(Resolution r)
    {
        cfg_.resolution = r;
        lf_fft_ = std::make_unique<StreamFft>(lf_fft_size(r), 256, 2000);
        lf_spectrum_ready_ = false;
        snap_.peak_count = 0;
        snap_.peaks = {};
        metrics_.rpm = {};
        publish_bands_meta();
    }

    void handle_discontinuity(std::uint64_t first_sample_index)
    {
        full_fft_->reset();
        lf_fft_->reset();
        decimator_.reset();
        lf_spectrum_ready_ = false;
        full_spectrum_ready_ = false;
        snap_.peak_count = 0;
        snap_.peaks = {};
        metrics_.rpm = {};
        ++metrics_.discontinuities;
        clear_band_samples();
        (void)first_sample_index;
    }

    void process(const std::int16_t* pcm, std::size_t frames, std::uint64_t first_sample_index)
    {
        if (!pcm || frames == 0)
            return;
        if (have_expected_sample_ && first_sample_index != expected_sample_)
            handle_discontinuity(first_sample_index);
        expected_sample_ = first_sample_index + frames;
        have_expected_sample_ = true;

        const auto now = std::chrono::steady_clock::now().time_since_epoch();
        metrics_.sample_index = first_sample_index + frames;
        metrics_.timestamp_ns =
            static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(now).count());
        level_meters_.ingest(pcm, frames, metrics_);
        metrics_.warming_up = !lf_spectrum_ready_;

        full_fft_->push_pcm16(pcm, frames, [&](const float* spec, std::size_t bins) {
            full_spectrum_ready_ = true;
            update_band(SpectrumBand::FullBandwidth, spec, bins, cfg_.sample_rate, 4096);
        });

        decim_chunk_.clear();
        decimator_.process(pcm, frames, decim_chunk_);
        if (!decim_chunk_.empty()) {
            lf_fft_->push_float(decim_chunk_.data(), decim_chunk_.size(),
                                [&](const float* spec, std::size_t bins) {
                                    lf_spectrum_ready_ = true;
                                    metrics_.warming_up = false;
                                    update_band(SpectrumBand::LowFrequency, spec, bins, 2000,
                                                lf_fft_size(cfg_.resolution));
                                    publish_peaks_and_rpm();
                                });
        }
        snap_.metrics = metrics_;
    }

    Snapshot snapshot() const { return snap_; }

    void set_peak_hold(bool v) { cfg_.peak_hold = v; }
    void reset_peak_hold()
    {
        for (auto& b : snap_.bands)
            b.peak_hold_dbfs = b.amplitude_dbfs;
    }
    void set_reference_rpm(float rpm) { reference_rpm_ = rpm; }
    void set_preferred_harmonic_order(int order)
    {
        preferred_harmonic_order_ = order < 1 ? 1 : (order > 24 ? 24 : order);
    }
    void clear_reference_rpm() { reference_rpm_ = 0.f; }

private:
    void clear_band_samples()
    {
        for (auto& band : snap_.bands) {
            band.amplitude_dbfs.fill(-120.f);
            band.peak_hold_dbfs.fill(-120.f);
        }
    }

    void publish_bands_meta()
    {
        snap_.bands[static_cast<std::size_t>(SpectrumBand::FullBandwidth)].bin_hz =
            full_fft_->fft.bin_hz(cfg_.sample_rate);
        snap_.bands[static_cast<std::size_t>(SpectrumBand::FullBandwidth)].bin_count =
            static_cast<std::uint32_t>(full_fft_->fft.bin_count());
        snap_.bands[static_cast<std::size_t>(SpectrumBand::LowFrequency)].bin_hz =
            lf_fft_->fft.bin_hz(2000);
        snap_.bands[static_cast<std::size_t>(SpectrumBand::LowFrequency)].bin_count =
            static_cast<std::uint32_t>(lf_fft_->fft.bin_count());
        clear_band_samples();
    }

    void update_band(SpectrumBand which, const float* spec, std::size_t bins, std::uint32_t rate,
                     std::size_t fft_size)
    {
        auto& band = snap_.bands[static_cast<std::size_t>(which)];
        band.bin_hz = static_cast<float>(rate) / static_cast<float>(fft_size);
        band.bin_count = static_cast<std::uint32_t>(bins);
        band.f0_hz = 0.f;
        const std::size_t n = std::min(bins, k_max_fft_bins);
        std::memcpy(band.amplitude_dbfs.data(), spec, n * sizeof(float));
        if (cfg_.peak_hold) {
            for (std::size_t i = 0; i < n; ++i)
                band.peak_hold_dbfs[i] = std::max(band.peak_hold_dbfs[i], spec[i]);
        } else {
            std::memcpy(band.peak_hold_dbfs.data(), spec, n * sizeof(float));
        }
    }

    void publish_peaks_and_rpm()
    {
        const auto& lf = snap_.bands[static_cast<std::size_t>(SpectrumBand::LowFrequency)];
        find_peaks(lf.amplitude_dbfs.data(), lf.bin_count, lf.bin_hz, k_max_spectral_peaks,
                   snap_.peaks, snap_.peak_count);
        metrics_.rpm =
            cfg_.track_rpm
                ? estimate_rpm(snap_.peaks, snap_.peak_count, cfg_.min_rpm, cfg_.max_rpm,
                               reference_rpm_, preferred_harmonic_order_)
                : RpmEstimate{};
    }

    Config cfg_;
    Metrics metrics_{};
    LevelMeters level_meters_{};
    std::unique_ptr<StreamFft> lf_fft_;
    std::unique_ptr<StreamFft> full_fft_;
    dsp::Decimator decimator_;
    std::vector<float> decim_chunk_;
    bool lf_spectrum_ready_ = false;
    bool full_spectrum_ready_ = false;
    bool have_expected_sample_ = false;
    std::uint64_t expected_sample_ = 0;
    float reference_rpm_ = 0.f;
    int preferred_harmonic_order_ = 1;
    Snapshot snap_{};
};

Analyzer::Analyzer(const Config& cfg)
    : impl_(std::make_unique<Impl>(cfg))
{
    published_ = impl_->snapshot();
}

Analyzer::~Analyzer() = default;

void Analyzer::reset()
{
    std::lock_guard lock(impl_mu_);
    impl_->reset();
    Snapshot snap = impl_->snapshot();
    std::lock_guard snap_lock(snap_mu_);
    snap.generation = generation_.fetch_add(1, std::memory_order_relaxed) + 1;
    published_ = snap;
}

void Analyzer::process(const std::int16_t* pcm, std::size_t frames, std::uint64_t first_sample_index)
{
    Snapshot snap;
    {
        std::lock_guard lock(impl_mu_);
        impl_->process(pcm, frames, first_sample_index);
        snap = impl_->snapshot();
        snap.generation = generation_.fetch_add(1, std::memory_order_relaxed) + 1;
    }
    std::lock_guard snap_lock(snap_mu_);
    published_ = snap;
}

void Analyzer::set_resolution(Resolution resolution)
{
    std::lock_guard lock(impl_mu_);
    impl_->set_resolution(resolution);
}

void Analyzer::set_reference_rpm(float rpm)
{
    std::lock_guard lock(impl_mu_);
    impl_->set_reference_rpm(rpm);
}
void Analyzer::set_preferred_harmonic_order(int order)
{
    std::lock_guard lock(impl_mu_);
    impl_->set_preferred_harmonic_order(order);
}
void Analyzer::clear_reference_rpm()
{
    std::lock_guard lock(impl_mu_);
    impl_->clear_reference_rpm();
}
void Analyzer::set_peak_hold(bool enabled)
{
    std::lock_guard lock(impl_mu_);
    impl_->set_peak_hold(enabled);
}
void Analyzer::reset_peak_hold()
{
    std::lock_guard lock(impl_mu_);
    impl_->reset_peak_hold();
}

bool Analyzer::read_snapshot(Snapshot& out) const
{
    std::lock_guard lock(snap_mu_);
    out = published_;
    return out.generation != 0;
}

} // namespace pm::audio::analysis
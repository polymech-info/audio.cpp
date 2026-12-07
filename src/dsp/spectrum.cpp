#include "pm/audio/dsp/spectrum.hpp"

#include <pffft/pffft.h>

#include <cmath>
#include <cstring>
#include <stdexcept>
#include <vector>

namespace pm::audio::dsp {
namespace {

constexpr float k_pi = 3.14159265358979323846f;

struct PffftSetupDeleter {
    void operator()(PFFFT_Setup* value) const noexcept
    {
        if (value)
            pffft_destroy_setup(value);
    }
};

struct PffftAlignedDeleter {
    void operator()(float* value) const noexcept
    {
        if (value)
            pffft_aligned_free(value);
    }
};

using SetupPtr = std::unique_ptr<PFFFT_Setup, PffftSetupDeleter>;
using AlignedPtr = std::unique_ptr<float, PffftAlignedDeleter>;

AlignedPtr allocate(std::size_t n)
{
    return AlignedPtr(static_cast<float*>(pffft_aligned_malloc(n * sizeof(float))));
}

} // namespace

struct RealSpectrum::Impl {
    SetupPtr setup;
    AlignedPtr input;
    AlignedPtr output;
    AlignedPtr work;
};

RealSpectrum::RealSpectrum(std::size_t fft_size)
    : fft_size_(fft_size),
      bin_count_(fft_size / 2 + 1),
      impl_(std::make_unique<Impl>()),
      window_(std::make_unique<float[]>(fft_size))
{
    if (fft_size_ < 8 || (fft_size_ & (fft_size_ - 1)) != 0)
        throw std::invalid_argument("fft size must be a power of two");
    impl_->setup.reset(pffft_new_setup(static_cast<int>(fft_size_), PFFFT_REAL));
    impl_->input = allocate(fft_size_);
    impl_->output = allocate(fft_size_);
    impl_->work = allocate(fft_size_);
    if (!impl_->setup || !impl_->input || !impl_->output || !impl_->work)
        throw std::bad_alloc();

    window_sum_ = 0.f;
    for (std::size_t i = 0; i < fft_size_; ++i) {
        const float hann =
            0.5f - 0.5f * std::cos(2.f * k_pi * static_cast<float>(i)
                                   / static_cast<float>(fft_size_ - 1));
        window_[i] = hann;
        window_sum_ += hann;
    }
}

RealSpectrum::~RealSpectrum() = default;

float RealSpectrum::bin_hz(std::uint32_t sample_rate) const noexcept
{
    return static_cast<float>(sample_rate) / static_cast<float>(fft_size_);
}

void RealSpectrum::power_legacy(const std::int16_t* pcm, float* bins,
                                std::size_t bin_capacity) const
{
    if (!pcm || !bins || bin_capacity < bin_count_)
        return;
    for (std::size_t i = 0; i < fft_size_; ++i)
        impl_->input.get()[i] =
            static_cast<float>(pcm[i]) * window_[i] / k_pcm_full_scale;
    pffft_transform_ordered(impl_->setup.get(), impl_->input.get(),
                            impl_->output.get(), impl_->work.get(),
                            PFFFT_FORWARD);
    bins[0] = impl_->output.get()[0] * impl_->output.get()[0];
    bins[fft_size_ / 2] = impl_->output.get()[1] * impl_->output.get()[1];
    for (std::size_t k = 1; k < fft_size_ / 2; ++k) {
        const float re = impl_->output.get()[2 * k];
        const float im = impl_->output.get()[2 * k + 1];
        bins[k] = re * re + im * im;
    }
}

void RealSpectrum::amplitude_dbfs(const std::int16_t* pcm, float* bins,
                                  std::size_t bin_capacity) const
{
    if (!pcm || !bins || bin_capacity < bin_count_)
        return;
    std::vector<float> norm(fft_size_);
    for (std::size_t i = 0; i < fft_size_; ++i)
        norm[i] = static_cast<float>(pcm[i]) / k_pcm_full_scale;
    amplitude_dbfs(norm.data(), bins, bin_capacity);
}

void RealSpectrum::amplitude_dbfs(const float* normalized_pcm, float* bins,
                                  std::size_t bin_capacity) const
{
    if (!normalized_pcm || !bins || bin_capacity < bin_count_)
        return;
    for (std::size_t i = 0; i < fft_size_; ++i)
        impl_->input.get()[i] = normalized_pcm[i] * window_[i];
    pffft_transform_ordered(impl_->setup.get(), impl_->input.get(),
                            impl_->output.get(), impl_->work.get(),
                            PFFFT_FORWARD);
    const float norm = window_sum_ > 0.f ? window_sum_ : 1.f;
    auto to_db = [](float amp) {
        constexpr float e = 1.e-12f;
        return 20.f * std::log10(std::max(amp, e));
    };
    const float amp0 = std::abs(impl_->output.get()[0]) / norm;
    bins[0] = to_db(amp0);
    const float amp_nyq = std::abs(impl_->output.get()[1]) / norm;
    bins[fft_size_ / 2] = to_db(amp_nyq);
    for (std::size_t k = 1; k < fft_size_ / 2; ++k) {
        const float re = impl_->output.get()[2 * k];
        const float im = impl_->output.get()[2 * k + 1];
        const float mag = std::sqrt(re * re + im * im);
        const float amp = (2.f * mag) / norm;
        bins[k] = to_db(amp);
    }
}

} // namespace pm::audio::dsp
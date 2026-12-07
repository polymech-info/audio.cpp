#include "pm/audio/dsp/decimator.hpp"

#include "pm/audio/dsp/spectrum.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>

namespace pm::audio::dsp {
namespace {

constexpr float k_pi = 3.14159265358979323846f;

std::vector<float> design_lowpass(unsigned taps, float cutoff_hz, float sample_rate_hz)
{
    taps = std::max(9u, taps | 1u);
    std::vector<float> h(taps, 0.f);
    const float fc = cutoff_hz / sample_rate_hz;
    const int center = static_cast<int>(taps / 2);
    float sum = 0.f;
    for (unsigned i = 0; i < taps; ++i) {
        const int n = static_cast<int>(i) - center;
        const float ideal =
            n == 0 ? 2.f * fc
                   : std::sin(2.f * k_pi * fc * static_cast<float>(n))
                         / (k_pi * static_cast<float>(n));
        const float win =
            0.54f - 0.46f * std::cos(2.f * k_pi * static_cast<float>(i)
                                     / static_cast<float>(taps - 1));
        h[i] = ideal * win;
        sum += h[i];
    }
    if (sum > 0.f) {
        for (float& v : h)
            v /= sum;
    }
    return h;
}

struct FirDecimateStage {
    unsigned factor = 1;
    unsigned phase = 0;
    std::vector<float> taps;
    std::vector<float> state;
    std::size_t state_pos = 0;

    FirDecimateStage(unsigned decimate_factor, float input_rate_hz, float cutoff_hz,
                     unsigned num_taps)
        : factor(std::max(1u, decimate_factor)),
          taps(design_lowpass(num_taps, cutoff_hz, input_rate_hz)),
          state(taps.size(), 0.f)
    {
    }

    void reset()
    {
        std::fill(state.begin(), state.end(), 0.f);
        state_pos = 0;
        phase = 0;
    }

    float push(float x)
    {
        state[state_pos] = x;
        state_pos = (state_pos + 1) % state.size();

        if (++phase < factor)
            return std::numeric_limits<float>::quiet_NaN();
        phase = 0;

        float y = 0.f;
        std::size_t idx = state_pos == 0 ? state.size() - 1 : state_pos - 1;
        for (float tap : taps) {
            y += tap * state[idx];
            idx = idx == 0 ? state.size() - 1 : idx - 1;
        }
        return y;
    }
};

} // namespace

struct Decimator::Impl {
    std::vector<FirDecimateStage> stages;
};

Decimator::~Decimator() = default;

Decimator::Decimator(unsigned input_rate_hz, unsigned output_rate_hz)
    : input_rate_(input_rate_hz),
      output_rate_(output_rate_hz),
      impl_(std::make_unique<Impl>())
{
    if (input_rate_hz != 48000u || output_rate_hz != 2000u)
        throw std::invalid_argument("Decimator: only 48000 Hz to 2000 Hz is supported");
    impl_->stages.emplace_back(FirDecimateStage{4, 48000.f, 5500.f, 127});
    impl_->stages.emplace_back(FirDecimateStage{3, 12000.f, 1800.f, 127});
    impl_->stages.emplace_back(FirDecimateStage{2, 4000.f, 900.f, 127});
}

void Decimator::reset()
{
    for (auto& s : impl_->stages)
        s.reset();
}

void Decimator::process(const std::int16_t* pcm, std::size_t frames, std::vector<float>& out)
{
    if (!pcm || frames == 0)
        return;
    for (std::size_t i = 0; i < frames; ++i) {
        float x = static_cast<float>(pcm[i]) / k_pcm_full_scale;
        for (auto& stage : impl_->stages) {
            x = stage.push(x);
            if (std::isnan(x))
                break;
        }
        if (!std::isnan(x))
            out.push_back(x);
    }
}

} // namespace pm::audio::dsp
#pragma once

#include <cmath>

namespace pm::audio::dsp {

struct Biquad {
    float b0 = 1.f;
    float b1 = 0.f;
    float b2 = 0.f;
    float a1 = 0.f;
    float a2 = 0.f;
    float z1 = 0.f;
    float z2 = 0.f;

    void reset() noexcept
    {
        z1 = z2 = 0.f;
    }

    float process(float x) noexcept
    {
        const float y = b0 * x + z1;
        z1 = b1 * x - a1 * y + z2;
        z2 = b2 * x - a2 * y;
        return y;
    }

    void set_lowpass(float sample_rate, float hz, float q = 0.707f) noexcept;
    void set_highpass(float sample_rate, float hz, float q = 0.707f) noexcept;
    void set_bandpass(float sample_rate, float center_hz, float q) noexcept;
    void set_notch(float sample_rate, float center_hz, float q) noexcept;
};

inline void Biquad::set_lowpass(const float sample_rate, float hz, float q) noexcept
{
    if (sample_rate <= 0.f)
        return;
    hz = hz < 20.f ? 20.f : hz;
    if (hz > sample_rate * 0.45f)
        hz = sample_rate * 0.45f;
    const float w0 = 2.f * 3.14159265f * hz / sample_rate;
    const float cos_w0 = std::cos(w0);
    const float sin_w0 = std::sin(w0);
    const float alpha = sin_w0 / (2.f * q);
    const float a0 = 1.f + alpha;
    b0 = ((1.f - cos_w0) * 0.5f) / a0;
    b1 = (1.f - cos_w0) / a0;
    b2 = b0;
    a1 = (-2.f * cos_w0) / a0;
    a2 = (1.f - alpha) / a0;
}

inline void Biquad::set_highpass(const float sample_rate, float hz, float q) noexcept
{
    if (sample_rate <= 0.f)
        return;
    hz = hz < 20.f ? 20.f : hz;
    if (hz > sample_rate * 0.45f)
        hz = sample_rate * 0.45f;
    const float w0 = 2.f * 3.14159265f * hz / sample_rate;
    const float cos_w0 = std::cos(w0);
    const float sin_w0 = std::sin(w0);
    const float alpha = sin_w0 / (2.f * q);
    const float a0 = 1.f + alpha;
    b0 = ((1.f + cos_w0) * 0.5f) / a0;
    b1 = (-1.f - cos_w0) / a0;
    b2 = b0;
    a1 = (-2.f * cos_w0) / a0;
    a2 = (1.f - alpha) / a0;
}

inline void Biquad::set_bandpass(const float sample_rate, float center_hz, float q) noexcept
{
    if (sample_rate <= 0.f || q < 0.05f)
        return;
    float hz = center_hz < 20.f ? 20.f : center_hz;
    if (hz > sample_rate * 0.45f)
        hz = sample_rate * 0.45f;
    const float w0 = 2.f * 3.14159265f * hz / sample_rate;
    const float cos_w0 = std::cos(w0);
    const float sin_w0 = std::sin(w0);
    const float alpha = sin_w0 / (2.f * q);
    const float a0 = 1.f + alpha;
    b0 = alpha / a0;
    b1 = 0.f;
    b2 = -alpha / a0;
    a1 = (-2.f * cos_w0) / a0;
    a2 = (1.f - alpha) / a0;
}

inline void Biquad::set_notch(const float sample_rate, float center_hz, float q) noexcept
{
    if (sample_rate <= 0.f || q < 0.05f)
        return;
    float hz = center_hz < 20.f ? 20.f : center_hz;
    if (hz > sample_rate * 0.45f)
        hz = sample_rate * 0.45f;
    const float w0 = 2.f * 3.14159265f * hz / sample_rate;
    const float cos_w0 = std::cos(w0);
    const float sin_w0 = std::sin(w0);
    const float alpha = sin_w0 / (2.f * q);
    const float a0 = 1.f + alpha;
    b0 = 1.f / a0;
    b1 = (-2.f * cos_w0) / a0;
    b2 = b0;
    a1 = b1;
    a2 = (1.f - alpha) / a0;
}

} // namespace pm::audio::dsp
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace pm::audio::dsp {

// Staged FIR decimation 48 kHz → 2 kHz (×4 ×3 ×2) for low-frequency machine analysis.
class Decimator {
public:
    // input_rate_hz must be 48000; output is 2000 Hz mono float in ~[-1, 1].
    Decimator(unsigned input_rate_hz, unsigned output_rate_hz);
    ~Decimator();

    Decimator(const Decimator&) = delete;
    Decimator& operator=(const Decimator&) = delete;

    void reset();

    void process(const std::int16_t* pcm, std::size_t frames, std::vector<float>& out);

    unsigned input_rate() const noexcept { return input_rate_; }
    unsigned output_rate() const noexcept { return output_rate_; }

private:
    struct Impl;
    unsigned input_rate_ = 48000;
    unsigned output_rate_ = 2000;
    std::unique_ptr<Impl> impl_;
};

} // namespace pm::audio::dsp
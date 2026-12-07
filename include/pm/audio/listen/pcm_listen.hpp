#pragma once

#include "pm/audio/dsp/biquad.hpp"

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>

struct ma_device;

namespace pm::audio::listen {

enum class ListenMode : std::uint8_t {
    Off = 0,
    Raw,
    Bandpass,
    Notch,
    Track,
    Envelope,
};

struct ListenConfig {
    ListenMode mode = ListenMode::Off;
    bool follow_analysis_limits = false;
    float low_hz = 200.f;
    float high_hz = 4000.f;
    float center_hz = 1000.f;
    float bandwidth_hz = 200.f;
    float gain_db = -6.f;
    bool ab_filtered = true;
    bool muted = true;
    bool output_limiter = true;
    std::uint64_t track_id = 0;
    float repetition_hz = 0.f;
};

class PcmListenSink {
public:
    PcmListenSink();
    ~PcmListenSink();

    PcmListenSink(const PcmListenSink&) = delete;
    PcmListenSink& operator=(const PcmListenSink&) = delete;

    void set_device_name(const std::string& name);
    const std::string& device_name() const noexcept { return device_name_; }

    void set_config(const ListenConfig& cfg);
    ListenConfig config() const;

    void set_active(bool on);
    bool active() const noexcept { return active_.load(std::memory_order_relaxed); }

    void reset_filters();
    void push_pcm(const std::int16_t* pcm, std::size_t frames);
    bool was_rerouted() const noexcept { return rerouted_.load(std::memory_order_relaxed); }
    void clear_rerouted() noexcept { rerouted_.store(false, std::memory_order_relaxed); }
    void notify_rerouted() noexcept { rerouted_.store(true, std::memory_order_relaxed); }

private:
    struct Impl;
    Impl* impl_ = nullptr;
    std::string device_name_;
    std::atomic<bool> active_{false};
    std::atomic<bool> rerouted_{false};
    mutable std::mutex cfg_mu_;
    ListenConfig cfg_{};
    dsp::Biquad hp_{};
    dsp::Biquad lp_{};
    dsp::Biquad bp_{};
    dsp::Biquad notch_{};
    float track_hz_smoothed_ = 1000.f;
    float env_follow_ = 0.f;
    float env_prev_ = 0.f;
    float sonify_phase_ = 0.f;
    float pulse_amp_ = 0.f;
    float click_amp_ = 0.f;
    float click_osc_ = 0.f;
    float limit_gain_ = 1.f;
    void ensure_coefficients(float sample_rate) noexcept;
    float process_sample(float x, const ListenConfig& c, float sample_rate) noexcept;
};

} // namespace pm::audio::listen
#include "pm/audio/listen/pcm_listen.hpp"

#include "pm/audio/ring.hpp"

#include <miniaudio.h>

#include <algorithm>
#include <cmath>
#include <cstring>
namespace pm::audio::listen {
namespace {

constexpr std::uint32_t k_rate = 48000;
constexpr std::uint32_t k_channels = 1;
constexpr float k_pi = 3.14159265f;

static bool name_matches_device(const char* device, const char* want)
{
    if (!device || !want || !*want)
        return false;
    for (const char *a = device, *b = want; *a || *b; ++a, ++b) {
        char ca = *a;
        char cb = *b;
        if (ca >= 'A' && ca <= 'Z')
            ca = static_cast<char>(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z')
            cb = static_cast<char>(cb - 'A' + 'a');
        if (ca != cb)
            return false;
    }
    return true;
}

static bool name_contains_device(const char* haystack, const char* needle)
{
    if (!haystack || !needle || !*needle)
        return false;
    for (const char *h = haystack; *h; ++h) {
        if (name_matches_device(h, needle))
            return true;
    }
    return false;
}

float db_to_linear(float db)
{
    return std::pow(10.f, db / 20.f);
}

float hz_to_q(float center_hz, float bandwidth_hz)
{
    if (bandwidth_hz < 1.f)
        bandwidth_hz = 1.f;
    if (center_hz < 20.f)
        center_hz = 20.f;
    return center_hz / bandwidth_hz;
}

struct SinkState {
    AudioRingBuffer ring{};
    std::atomic<bool> stop{false};
    ma_device device{};
    ma_device_id playback_id{};
    bool device_open = false;
    std::string opened_name;
    PcmListenSink* owner = nullptr;
};

static void silence(void* output, ma_uint32 frames)
{
    std::memset(output, 0, frames * k_channels * sizeof(std::int16_t));
}

static void data_callback(ma_device* dev, void* output, const void*, ma_uint32 frame_count)
{
    auto* st = static_cast<SinkState*>(dev->pUserData);
    if (!st || st->stop.load(std::memory_order_acquire)) {
        silence(output, frame_count);
        return;
    }
    const size_t need = static_cast<size_t>(frame_count) * k_channels * sizeof(std::int16_t);
    const size_t got = st->ring.pop(output, need);
    if (got < need)
        std::memset(static_cast<char*>(output) + got, 0, need - got);
}

bool open_playback(SinkState& st, const std::string& name, PcmListenSink* owner)
{
    if (st.device_open) {
        ma_device_stop(&st.device);
        ma_device_uninit(&st.device);
        st.device_open = false;
    }
    ma_device_config cfg = ma_device_config_init(ma_device_type_playback);
    cfg.playback.format = ma_format_s16;
    cfg.playback.channels = k_channels;
    cfg.sampleRate = k_rate;
    cfg.dataCallback = data_callback;
    cfg.notificationCallback = [](const ma_device_notification* n) {
        if (!n || !n->pDevice)
            return;
        auto* st = static_cast<SinkState*>(n->pDevice->pUserData);
        if (!st || !st->owner)
            return;
        if (n->type == ma_device_notification_type_rerouted
            || n->type == ma_device_notification_type_stopped)
            st->owner->notify_rerouted();
    };
    st.owner = owner;
    cfg.pUserData = &st;

    if (!name.empty()) {
        ma_context ctx{};
        if (ma_context_init(nullptr, 0, nullptr, &ctx) == MA_SUCCESS) {
            ma_device_info* outs = nullptr;
            ma_uint32 n_out = 0;
            ma_device_info* ins = nullptr;
            ma_uint32 n_in = 0;
            if (ma_context_get_devices(&ctx, &outs, &n_out, &ins, &n_in) == MA_SUCCESS) {
                for (ma_uint32 i = 0; i < n_out; ++i) {
                    if (name_matches_device(outs[i].name, name.c_str())
                        || name_contains_device(outs[i].name, name.c_str())) {
                        st.playback_id = outs[i].id;
                        cfg.playback.pDeviceID = &st.playback_id;
                        break;
                    }
                }
            }
            ma_context_uninit(&ctx);
        }
    }

    if (ma_device_init(nullptr, &cfg, &st.device) != MA_SUCCESS)
        return false;
    if (ma_device_start(&st.device) != MA_SUCCESS) {
        ma_device_uninit(&st.device);
        return false;
    }
    st.device_open = true;
    st.opened_name = name;
    return true;
}

void close_playback(SinkState& st)
{
    if (!st.device_open)
        return;
    ma_device_stop(&st.device);
    ma_device_uninit(&st.device);
    st.device_open = false;
    st.opened_name.clear();
}

} // namespace

struct PcmListenSink::Impl {
    SinkState playback;
};

PcmListenSink::PcmListenSink() : impl_(new Impl()) {}

PcmListenSink::~PcmListenSink()
{
    set_active(false);
    delete impl_;
    impl_ = nullptr;
}

void PcmListenSink::set_device_name(const std::string& name)
{
    if (device_name_ == name)
        return;
    device_name_ = name;
    if (active_.load(std::memory_order_relaxed) && impl_) {
        close_playback(impl_->playback);
        (void)open_playback(impl_->playback, device_name_, this);
        impl_->playback.opened_name = device_name_;
    }
}

void PcmListenSink::set_config(const ListenConfig& cfg)
{
    std::lock_guard lock(cfg_mu_);
    cfg_ = cfg;
}

ListenConfig PcmListenSink::config() const
{
    std::lock_guard lock(cfg_mu_);
    return cfg_;
}

void PcmListenSink::set_active(bool on)
{
    if (!impl_) {
        active_.store(on, std::memory_order_release);
        return;
    }
    if (on && active_.load(std::memory_order_relaxed) && impl_->playback.device_open
        && impl_->playback.opened_name == device_name_) {
        return;
    }
    active_.store(on, std::memory_order_release);
    if (!on) {
        impl_->playback.stop.store(true, std::memory_order_release);
        close_playback(impl_->playback);
        impl_->playback.ring.cancel();
        return;
    }
    impl_->playback.stop.store(false, std::memory_order_release);
    impl_->playback.ring.reopen();
    if (!open_playback(impl_->playback, device_name_, this)) {
        active_.store(false, std::memory_order_release);
        return;
    }
    impl_->playback.opened_name = device_name_;
}

void PcmListenSink::reset_filters()
{
    hp_.reset();
    lp_.reset();
    bp_.reset();
    notch_.reset();
    env_follow_ = 0.f;
    env_prev_ = 0.f;
    sonify_phase_ = 0.f;
    pulse_amp_ = 0.f;
    click_amp_ = 0.f;
    click_osc_ = 0.f;
    limit_gain_ = 1.f;
    impl_->playback.ring.reopen();
}

void PcmListenSink::ensure_coefficients(const float sample_rate) noexcept
{
    ListenConfig c;
    {
        std::lock_guard lock(cfg_mu_);
        c = cfg_;
    }
  float lo = c.low_hz;
    float hi = c.high_hz;
    if (hi < lo + 20.f)
        hi = lo + 20.f;
    hp_.set_highpass(sample_rate, lo);
    lp_.set_lowpass(sample_rate, hi);
    const float bw = c.bandwidth_hz < 10.f ? 10.f : c.bandwidth_hz;
    const float q = hz_to_q(track_hz_smoothed_, bw);
    bp_.set_bandpass(sample_rate, track_hz_smoothed_, q);
    notch_.set_notch(sample_rate, c.center_hz, std::max(2.f, c.center_hz / bw));
}

float PcmListenSink::process_sample(float x, const ListenConfig& c, const float sample_rate) noexcept
{
    const float target_hz = c.center_hz < 20.f ? 20.f : c.center_hz;
    float y = x;
    switch (c.mode) {
    case ListenMode::Raw:
        break;
    case ListenMode::Bandpass:
        y = hp_.process(x);
        y = lp_.process(y);
        break;
    case ListenMode::Notch: {
        const float n = notch_.process(x);
        y = x - n;
        break;
    }
    case ListenMode::Track:
        y = bp_.process(x);
        break;
    case ListenMode::Envelope: {
        const float bp = lp_.process(hp_.process(x));
        const float a = std::abs(bp);
        env_prev_ = env_follow_;
        env_follow_ = 0.93f * env_follow_ + 0.07f * a;
        const float thresh = 0.018f;
        if (env_follow_ > thresh && env_prev_ <= thresh)
            click_amp_ = 1.f;
        click_amp_ *= 0.9988f;
        click_osc_ += 1400.f / sample_rate;
        if (click_osc_ > 1.f)
            click_osc_ -= 1.f;
        const float click =
            click_amp_ * std::sin(click_osc_ * 2.f * k_pi) * 0.45f;
        float pulse = 0.f;
        if (c.repetition_hz > 0.15f) {
            sonify_phase_ += c.repetition_hz / sample_rate;
            if (sonify_phase_ >= 1.f) {
                sonify_phase_ -= 1.f;
                pulse_amp_ = 1.f;
            }
            pulse_amp_ *= 0.9975f;
            pulse = pulse_amp_ * 0.5f;
        }
        if (c.repetition_hz > 0.15f)
            y = 0.55f * pulse + 0.35f * click + 0.25f * env_follow_;
        else
            y = 0.55f * click + 0.65f * env_follow_;
        break;
    }
    default:
        y = 0.f;
        break;
    }

    const float wet = c.ab_filtered ? y : x;
    float out = wet * db_to_linear(c.gain_db);

    if (c.output_limiter) {
        const float peak = std::abs(out);
        const float ceiling = 0.89f;
        if (peak > ceiling) {
            const float g = ceiling / peak;
            limit_gain_ = std::min(limit_gain_, g);
        } else {
            limit_gain_ = std::min(1.f, limit_gain_ * 1.002f);
        }
        out *= limit_gain_;
    }
    return out;
}

void PcmListenSink::push_pcm(const std::int16_t* pcm, const std::size_t frames)
{
    if (!pcm || frames == 0 || !active_.load(std::memory_order_acquire) || !impl_)
        return;
    ListenConfig c = config();
    if (c.muted || c.mode == ListenMode::Off)
        return;

    track_hz_smoothed_ += 0.01f * ((c.center_hz < 20.f ? 20.f : c.center_hz) - track_hz_smoothed_);
    ensure_coefficients(static_cast<float>(k_rate));

    std::int16_t chunk[2048];
    std::size_t off = 0;
    while (off < frames) {
        const std::size_t n = std::min(frames - off, static_cast<std::size_t>(2048));
        for (std::size_t i = 0; i < n; ++i) {
            const float x = static_cast<float>(pcm[off + i]) / 32768.f;
            float sample = process_sample(x, c, static_cast<float>(k_rate));
            if (sample > 1.f)
                sample = 1.f;
            if (sample < -1.f)
                sample = -1.f;
            chunk[i] = static_cast<std::int16_t>(sample * 32767.f);
        }
        (void)impl_->playback.ring.push(chunk, n * sizeof(std::int16_t));
        off += n;
    }
}

} // namespace pm::audio::listen
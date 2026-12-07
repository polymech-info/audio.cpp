#include "pm/audio/monitor.hpp"

#include "pm/audio/log.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <optional>
#include <fstream>
#include <sstream>
#include <utility>

namespace pm::audio::monitor {
namespace {

constexpr double k_floor_db = -120.0;
constexpr double k_full_scale = 32768.0;
constexpr int k_gap_ms = 80;
constexpr int k_gap_total_ms = 150;

bool pcm_ok(const Config& cfg) noexcept
{
    return cfg.sample_rate >= 8000 && cfg.sample_rate <= 48000
        && (cfg.channels == 1 || cfg.channels == 2);
}

uint16_t read_u16(const uint8_t* p)
{
    return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
}

uint32_t read_u32(const uint8_t* p)
{
    return static_cast<uint32_t>(p[0])
        | (static_cast<uint32_t>(p[1]) << 8)
        | (static_cast<uint32_t>(p[2]) << 16)
        | (static_cast<uint32_t>(p[3]) << 24);
}

int clamp_int(int value, int lo, int hi)
{
    return std::max(lo, std::min(hi, value));
}

} // namespace

double window_rms_dbfs(const int16_t* samples, std::size_t count, int channels) noexcept
{
    if (!samples || count == 0 || channels < 1)
        return k_floor_db;
    if (channels > 2)
        channels = 2;

    auto channel_amp = [&](int channel) {
        double sum = 0.0;
        std::size_t n = 0;
        for (std::size_t i = static_cast<std::size_t>(channel); i < count; i += static_cast<std::size_t>(channels)) {
            const double v = static_cast<double>(samples[i]);
            sum += v * v;
            ++n;
        }
        if (n == 0)
            return 0.0;
        return std::sqrt(sum / static_cast<double>(n)) / k_full_scale;
    };

    double amp = channel_amp(0);
    if (channels == 2)
        amp = std::max(amp, channel_amp(1));
    if (amp <= 1e-7)
        return k_floor_db;
    return 20.0 * std::log10(amp);
}

Config clamp(Config in) noexcept
{
    Config out = in;
    // The host's PCM rate and channel count are the file format. Do not invent another one.
    out.sample_rate = in.sample_rate;
    out.channels = in.channels;
    out.start_dbfs = clamp_int(in.start_dbfs, -60, -5);
    out.release_offset_db = clamp_int(in.release_offset_db, 1, 30);
    out.attack_ms = clamp_int(in.attack_ms, 20, 2000);
    out.pre_roll_ms = clamp_int(in.pre_roll_ms, 0, 30000);
    out.post_roll_ms = clamp_int(in.post_roll_ms, 0, 30000);
    out.max_clip_ms = clamp_int(in.max_clip_ms, 5000, 8 * 60 * 60 * 1000);
    out.window_ms = clamp_int(in.window_ms, 10, 100);
    const int span = out.pre_roll_ms + out.attack_ms + out.window_ms;
    if (out.max_clip_ms < span)
        out.max_clip_ms = span;
    out.record = in.record;
    out.alarm = in.alarm;
    return out;
}

Station::Station(Config config)
    : cfg_(clamp(std::move(config)))
{
    if (!pcm_ok(cfg_)) {
        pm::audio::log::warn("monitor unsupported_format rate=" + std::to_string(cfg_.sample_rate)
            + " channels=" + std::to_string(cfg_.channels));
        return;
    }
    if (cfg_.record) {
        const int64_t window = std::max<int64_t>(ms_to_frames(cfg_.window_ms), 1);
        // The attack may contain short dips, so the ring has to hold the whole span.
        int64_t span = ms_to_frames(cfg_.attack_ms) + ms_to_frames(k_gap_total_ms);
        span = ((span + window - 1) / window) * window;
        const int64_t frames = ms_to_frames(cfg_.pre_roll_ms) + span;
        const std::size_t cap = static_cast<std::size_t>(frames) * static_cast<std::size_t>(cfg_.channels);
        ring_.assign(cap, 0);
    }
    log_line("ready", k_floor_db, 0, 0, 0, false);
}

int Station::ring_ms() const noexcept
{
    if (cfg_.sample_rate <= 0 || cfg_.channels <= 0)
        return 0;
    const int64_t frames = static_cast<int64_t>(ring_count_ / static_cast<std::size_t>(cfg_.channels));
    return frames_to_ms(frames);
}

std::size_t Station::window_samples() const noexcept
{
    const int64_t frames = ms_to_frames(cfg_.window_ms);
    if (frames <= 0)
        return static_cast<std::size_t>(cfg_.channels);
    return static_cast<std::size_t>(frames) * static_cast<std::size_t>(cfg_.channels);
}

int64_t Station::ms_to_frames(int ms) const noexcept
{
    if (ms <= 0 || cfg_.sample_rate <= 0)
        return 0;
    return (static_cast<int64_t>(ms) * cfg_.sample_rate) / 1000;
}

int Station::frames_to_ms(int64_t frames) const noexcept
{
    if (frames <= 0 || cfg_.sample_rate <= 0)
        return 0;
    const int64_t ms = (frames * 1000) / cfg_.sample_rate;
    if (ms > 2147483647)
        return 2147483647;
    return static_cast<int>(ms);
}

void Station::reset_attack() noexcept
{
    attack_ = 0;
    attack_origin_ = 0;
    attack_gap_ = 0;
    attack_gap_total_ = 0;
}

void Station::push_ring(const int16_t* samples, std::size_t count)
{
    if (ring_.empty() || !samples || count == 0)
        return;
    for (std::size_t i = 0; i < count; ++i) {
        ring_[ring_pos_] = samples[i];
        ring_pos_ = (ring_pos_ + 1) % ring_.size();
        if (ring_count_ < ring_.size())
            ++ring_count_;
    }
}

std::vector<int16_t> Station::take_ring()
{
    std::vector<int16_t> out;
    out.reserve(ring_count_);
    if (ring_.empty() || ring_count_ == 0)
        return out;
    const std::size_t start = (ring_pos_ + ring_.size() - ring_count_) % ring_.size();
    for (std::size_t i = 0; i < ring_count_; ++i)
        out.push_back(ring_[(start + i) % ring_.size()]);
    clear_ring();
    return out;
}

void Station::clear_ring() noexcept
{
    ring_pos_ = 0;
    ring_count_ = 0;
}

void Station::log_line(const char* what, double db, int duration_ms, int pcm_samples, int trigger_ms, bool continuation) const
{
    std::ostringstream line;
    line.setf(std::ios::fixed);
    line.precision(1);
    line << "monitor " << what
         << " phase=" << (phase_ == Phase::Recording ? "recording" : "waiting")
         << " frame=" << at_
         << " db=" << db
         << " ring_ms=" << ring_ms()
         << " attack_ms=" << frames_to_ms(attack_)
         << " quiet_ms=" << frames_to_ms(quiet_)
         << " record=" << (cfg_.record ? 1 : 0)
         << " alarm=" << (cfg_.alarm ? 1 : 0)
         << " duration_ms=" << duration_ms
         << " pcm_samples=" << pcm_samples
         << " trigger_ms=" << trigger_ms
         << " continuation=" << (continuation ? 1 : 0);
    pm::audio::log::info(line.str());
}

void Station::append_pcm(const int16_t* samples, std::size_t count, double level_dbfs, std::vector<Event>& out)
{
    if (!cfg_.record || !samples || count == 0)
        return;
    Event ev;
    ev.kind = EventKind::ClipPcm;
    ev.phase = Phase::Recording;
    ev.level_dbfs = level_dbfs;
    ev.at_frame = at_;
    ev.record = true;
    ev.alarm = cfg_.alarm;
    ev.pcm.assign(samples, samples + count);
    out.push_back(std::move(ev));
}

void Station::open_from_ring(std::vector<Event>& out)
{
    std::vector<int16_t> pcm = take_ring();
    const int64_t frames = static_cast<int64_t>(pcm.size() / static_cast<std::size_t>(cfg_.channels));
    const int64_t since_onset = at_ >= attack_origin_ ? at_ - attack_origin_ : frames;
    const int64_t lead = frames > since_onset ? frames - since_onset : 0;
    phase_ = Phase::Recording;
    clip_ = frames;
    quiet_ = 0;
    reset_attack();
    alarm_sent_ = false;
    Event ev;
    ev.kind = EventKind::ClipOpen;
    ev.phase = Phase::Recording;
    ev.level_dbfs = level_dbfs_;
    ev.at_frame = at_;
    ev.duration_ms = frames_to_ms(frames);
    ev.trigger_offset_ms = frames_to_ms(lead);
    ev.ring_ms = ev.trigger_offset_ms;
    ev.record = cfg_.record;
    ev.alarm = cfg_.alarm;
    if (cfg_.record)
        ev.pcm = std::move(pcm);
    log_line("clip_open", level_dbfs_, ev.duration_ms, static_cast<int>(ev.pcm.size()), ev.trigger_offset_ms, false);
    out.push_back(std::move(ev));
    if (cfg_.alarm) {
        Event alarm;
        alarm.kind = EventKind::Alarm;
        alarm.phase = Phase::Recording;
        alarm.level_dbfs = level_dbfs_;
        alarm.at_frame = at_;
        alarm.record = cfg_.record;
        alarm.alarm = true;
        log_line("alarm", level_dbfs_, 0, 0, 0, false);
        out.push_back(std::move(alarm));
        alarm_sent_ = true;
    }
}

void Station::open_from_window(const int16_t* samples, std::size_t count, std::vector<Event>& out, bool continuation)
{
    const int64_t frames = static_cast<int64_t>(count / static_cast<std::size_t>(cfg_.channels));
    phase_ = Phase::Recording;
    clip_ = frames;
    reset_attack();
    if (!continuation) {
        quiet_ = 0;
        alarm_sent_ = false;
    }
    clear_ring();
    Event ev;
    ev.kind = EventKind::ClipOpen;
    ev.phase = Phase::Recording;
    ev.level_dbfs = level_dbfs_;
    ev.at_frame = at_;
    ev.duration_ms = frames_to_ms(frames);
    ev.continuation = continuation;
    ev.record = cfg_.record;
    ev.alarm = cfg_.alarm;
    if (cfg_.record && samples && count)
        ev.pcm.assign(samples, samples + count);
    log_line(continuation ? "clip_rotate" : "clip_open", ev.level_dbfs, ev.duration_ms,
        static_cast<int>(ev.pcm.size()), 0, continuation);
    out.push_back(std::move(ev));
    if (cfg_.alarm && !continuation) {
        Event alarm;
        alarm.kind = EventKind::Alarm;
        alarm.phase = Phase::Recording;
        alarm.level_dbfs = level_dbfs_;
        alarm.at_frame = at_;
        alarm.continuation = continuation;
        alarm.record = cfg_.record;
        alarm.alarm = true;
        log_line("alarm", ev.level_dbfs, 0, 0, 0, continuation);
        out.push_back(std::move(alarm));
        alarm_sent_ = true;
    }
}

void Station::rotate_clip(const int16_t* samples, std::size_t count, int64_t frames, bool below_release,
                          std::vector<Event>& out)
{
    Event closed;
    closed.kind = EventKind::ClipClose;
    closed.phase = Phase::Recording;
    closed.level_dbfs = level_dbfs_;
    closed.at_frame = at_ - frames;
    closed.duration_ms = frames_to_ms(clip_);
    closed.continuation = true;
    closed.record = cfg_.record;
    closed.alarm = cfg_.alarm;
    log_line("clip_close", level_dbfs_, closed.duration_ms, 0, 0, true);
    out.push_back(std::move(closed));
    const int64_t kept_quiet = below_release ? quiet_ : 0;
    open_from_window(samples, count, out, true);
    quiet_ = below_release ? kept_quiet + frames : 0;
    const int64_t post = ms_to_frames(cfg_.post_roll_ms);
    if (below_release && quiet_ >= post)
        close_clip(out);
}

void Station::close_clip(std::vector<Event>& out)
{
    Event ev;
    ev.kind = EventKind::ClipClose;
    ev.phase = Phase::Waiting;
    ev.at_frame = at_;
    ev.duration_ms = frames_to_ms(clip_);
    ev.record = cfg_.record;
    ev.alarm = cfg_.alarm;
    log_line("clip_close", k_floor_db, ev.duration_ms, 0, 0, false);
    phase_ = Phase::Waiting;
    clip_ = 0;
    quiet_ = 0;
    reset_attack();
    alarm_sent_ = false;
    clear_ring();
    out.push_back(std::move(ev));
}

void Station::handle_window(const int16_t* samples, std::size_t count, std::vector<Event>& out)
{
    const double db = window_rms_dbfs(samples, count, cfg_.channels);
    level_dbfs_ = db;
    const int64_t frames = static_cast<int64_t>(count / static_cast<std::size_t>(cfg_.channels));
    const bool loud = db >= static_cast<double>(cfg_.start_dbfs);
    const bool below_release = db < static_cast<double>(cfg_.start_dbfs - cfg_.release_offset_db);
    at_ += frames;

    if (pm::audio::log::trace_enabled()) {
        std::ostringstream line;
        line.setf(std::ios::fixed);
        line.precision(1);
        line << "monitor window phase=" << (phase_ == Phase::Recording ? "recording" : "waiting")
             << " frame=" << at_ << " db=" << db
             << " loud=" << (loud ? 1 : 0);
        pm::audio::log::trace(line.str());
    }

    const int64_t health = static_cast<int64_t>(cfg_.sample_rate) * 300;
    if (health > 0 && at_ - since_log_ >= health) {
        since_log_ = at_;
        log_line("health", db, frames_to_ms(clip_), 0, 0, false);
    }

    if (phase_ == Phase::Waiting) {
        push_ring(samples, count);
        if (loud) {
            if (attack_ == 0) {
                attack_origin_ = at_ - frames;
                attack_gap_ = 0;
                attack_gap_total_ = 0;
                if (pm::audio::log::debug_enabled())
                    pm::audio::log::debug("monitor attack frame=" + std::to_string(attack_origin_)
                        + " record=" + std::to_string(cfg_.record ? 1 : 0)
                        + " alarm=" + std::to_string(cfg_.alarm ? 1 : 0));
            }
            attack_ += frames;
            attack_gap_ = 0;
        } else if (attack_ > 0) {
            attack_gap_ += frames;
            attack_gap_total_ += frames;
            const int64_t gap_limit = ms_to_frames(k_gap_ms);
            const int64_t total_limit = ms_to_frames(k_gap_total_ms);
            const bool too_long = attack_gap_ >= gap_limit
                || attack_gap_total_ > total_limit
                || (at_ - attack_origin_) > ms_to_frames(cfg_.attack_ms) + total_limit;
            if (too_long) {
                if (pm::audio::log::debug_enabled())
                    pm::audio::log::debug("monitor attack_reset frame=" + std::to_string(at_)
                        + " attack_ms=" + std::to_string(frames_to_ms(attack_)));
                reset_attack();
            }
        }
        const int64_t need = ms_to_frames(cfg_.attack_ms);
        if (need > 0 && attack_ >= need) {
            if (ring_.empty())
                open_from_window(samples, count, out, false);
            else
                open_from_ring(out);
        }
        return;
    }

    const int64_t max_frames = ms_to_frames(cfg_.max_clip_ms);
    if (cfg_.record && clip_ > 0 && max_frames > 0 && clip_ + frames >= max_frames) {
        rotate_clip(samples, count, frames, below_release, out);
        return;
    }

    append_pcm(samples, count, db, out);
    clip_ += frames;
    if (below_release)
        quiet_ += frames;
    else
        quiet_ = 0;

    const int64_t post = ms_to_frames(cfg_.post_roll_ms);
    if (post >= 0 && quiet_ >= post && below_release) {
        close_clip(out);
        return;
    }
    if (cfg_.record && max_frames > 0 && clip_ >= max_frames)
        close_clip(out);
}

std::vector<Event> Station::push(const int16_t* samples, std::size_t count)
{
    std::vector<Event> out;
    if (!samples || count == 0 || !pcm_ok(cfg_))
        return out;
    pending_.insert(pending_.end(), samples, samples + count);
    const std::size_t win = window_samples();
    std::size_t off = 0;
    while (win > 0 && pending_.size() - off >= win) {
        handle_window(pending_.data() + off, win, out);
        off += win;
    }
    if (off > 0)
        pending_.erase(pending_.begin(), pending_.begin() + static_cast<std::ptrdiff_t>(off));
    return out;
}

std::vector<Event> Station::disarm()
{
    std::vector<Event> out;
    if (phase_ == Phase::Recording) {
        if (!pending_.empty() && cfg_.channels > 0) {
            const auto channels = static_cast<std::size_t>(cfg_.channels);
            const auto aligned = pending_.size() - (pending_.size() % channels);
            if (aligned < pending_.size() && pm::audio::log::debug_enabled())
                pm::audio::log::debug("monitor disarm dropped a partial frame");
            if (aligned > 0) {
                const int64_t frames = static_cast<int64_t>(aligned / channels);
                append_pcm(pending_.data(), aligned, level_dbfs_, out);
                clip_ += frames;
                at_ += frames;
            }
        }
        close_clip(out);
    } else if (attack_ > 0) {
        Event ev;
        ev.kind = EventKind::Discard;
        ev.phase = Phase::Waiting;
        ev.at_frame = at_;
        ev.duration_ms = frames_to_ms(attack_);
        ev.ring_ms = ring_ms();
        log_line("discard", level_dbfs_, ev.duration_ms, 0, 0, false);
        out.push_back(std::move(ev));
    }
    clear_ring();
    pending_.clear();
    reset_attack();
    quiet_ = 0;
    return out;
}

namespace {

bool chunk_fits(std::uint64_t payload, std::uint64_t chunk, std::uint64_t limit)
{
    const std::uint64_t padded = chunk + (chunk & 1u);
    return payload <= limit && padded <= limit - payload;
}

bool take_fmt(WavVerdict& verdict, const uint8_t* fmt)
{
    const uint16_t format = read_u16(fmt);
    verdict.channels = read_u16(fmt + 2);
    verdict.sample_rate = read_u32(fmt + 4);
    const uint32_t byte_rate = read_u32(fmt + 8);
    const uint16_t block = read_u16(fmt + 12);
    verdict.bits = read_u16(fmt + 14);
    if (format != 1 || verdict.bits != 16 || (verdict.channels != 1 && verdict.channels != 2)) {
        verdict.reason = "not_pcm16";
        return false;
    }
    if (verdict.sample_rate < 8000 || verdict.sample_rate > 384000) {
        verdict.reason = "rate";
        return false;
    }
    const uint32_t expect_block = static_cast<uint32_t>(verdict.channels) * 2u;
    if (block != expect_block || byte_rate != verdict.sample_rate * expect_block) {
        verdict.reason = "format";
        return false;
    }
    return true;
}

} // namespace

WavVerdict wav_pcm16(const uint8_t* bytes, std::size_t size)
{
    WavVerdict verdict;
    if (!bytes || size < 12) {
        verdict.reason = "short";
        return verdict;
    }
    if (std::memcmp(bytes, "RIFF", 4) != 0 || std::memcmp(bytes + 8, "WAVE", 4) != 0) {
        verdict.reason = "not_wav";
        return verdict;
    }
    const uint32_t riff = read_u32(bytes + 4);
    if (riff < 4 || static_cast<std::size_t>(riff) + 8 > size) {
        verdict.reason = "riff_size";
        return verdict;
    }
    bool saw_fmt = false;
    bool saw_data = false;
    std::size_t off = 12;
    const std::size_t end = static_cast<std::size_t>(riff) + 8;
    while (off + 8 <= end) {
        const uint32_t chunk = read_u32(bytes + off + 4);
        const std::size_t payload = off + 8;
        if (!chunk_fits(payload, chunk, end) || !chunk_fits(payload, chunk, size)) {
            verdict.reason = "truncated";
            verdict.data_bytes = chunk;
            return verdict;
        }
        if (std::memcmp(bytes + off, "fmt ", 4) == 0) {
            if (saw_fmt) {
                verdict.reason = "duplicate";
                return verdict;
            }
            if (chunk < 16) {
                verdict.reason = "fmt";
                return verdict;
            }
            if (!take_fmt(verdict, bytes + payload))
                return verdict;
            saw_fmt = true;
        } else if (std::memcmp(bytes + off, "data", 4) == 0) {
            if (saw_data) {
                verdict.reason = "duplicate";
                return verdict;
            }
            if (!saw_fmt) {
                verdict.reason = "data_before_fmt";
                return verdict;
            }
            const uint32_t align = static_cast<uint32_t>(verdict.channels) * 2u;
            if (align == 0 || chunk % align != 0) {
                verdict.reason = "block_align";
                return verdict;
            }
            verdict.data_bytes = chunk;
            saw_data = true;
        }
        off = payload + static_cast<std::size_t>(chunk) + (chunk & 1u);
    }
    if (off != end) {
        verdict.reason = "trailing";
        return verdict;
    }
    if (!saw_fmt || !saw_data) {
        verdict.reason = "missing_chunk";
        return verdict;
    }
    if (verdict.data_bytes == 0) {
        verdict.reason = "empty";
        return verdict;
    }
    verdict.ok = true;
    verdict.reason = "ok";
    return verdict;
}

namespace {

void write_u16(std::ostream& out, uint16_t value)
{
    const uint8_t bytes[2] = {
        static_cast<uint8_t>(value & 0xff),
        static_cast<uint8_t>((value >> 8) & 0xff),
    };
    out.write(reinterpret_cast<const char*>(bytes), 2);
}

void write_u32(std::ostream& out, uint32_t value)
{
    const uint8_t bytes[4] = {
        static_cast<uint8_t>(value & 0xff),
        static_cast<uint8_t>((value >> 8) & 0xff),
        static_cast<uint8_t>((value >> 16) & 0xff),
        static_cast<uint8_t>((value >> 24) & 0xff),
    };
    out.write(reinterpret_cast<const char*>(bytes), 4);
}

void write_wav_header(std::ostream& out, uint32_t rate, uint16_t channels, uint32_t data_bytes)
{
    const uint32_t block = static_cast<uint32_t>(channels) * 2u;
    out.write("RIFF", 4);
    write_u32(out, 36u + data_bytes);
    out.write("WAVE", 4);
    out.write("fmt ", 4);
    write_u32(out, 16);
    write_u16(out, 1);
    write_u16(out, channels);
    write_u32(out, rate);
    write_u32(out, rate * block);
    write_u16(out, static_cast<uint16_t>(block));
    write_u16(out, 16);
    out.write("data", 4);
    write_u32(out, data_bytes);
}

bool read_exact(std::istream& in, uint8_t* dst, std::size_t count)
{
    in.read(reinterpret_cast<char*>(dst), static_cast<std::streamsize>(count));
    return static_cast<std::size_t>(in.gcount()) == count;
}

} // namespace

WavVerdict wav_pcm16_file(const std::filesystem::path& path)
{
    WavVerdict verdict;
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        verdict.reason = "unreadable";
        return verdict;
    }
    in.seekg(0, std::ios::end);
    const auto end = in.tellg();
    if (end < 12) {
        verdict.reason = "short";
        return verdict;
    }
    const auto size = static_cast<std::uint64_t>(end);
    in.seekg(0);
    uint8_t head[12];
    if (!read_exact(in, head, 12)) {
        verdict.reason = "short";
        return verdict;
    }
    if (std::memcmp(head, "RIFF", 4) != 0 || std::memcmp(head + 8, "WAVE", 4) != 0) {
        verdict.reason = "not_wav";
        return verdict;
    }
    const uint32_t riff = read_u32(head + 4);
    if (riff < 4 || static_cast<std::uint64_t>(riff) + 8 > size) {
        verdict.reason = "riff_size";
        return verdict;
    }
    bool saw_fmt = false;
    bool saw_data = false;
    std::uint64_t off = 12;
    const std::uint64_t limit = static_cast<std::uint64_t>(riff) + 8;
    while (off + 8 <= limit) {
        in.seekg(static_cast<std::streamoff>(off));
        uint8_t chunk_head[8];
        if (!read_exact(in, chunk_head, 8)) {
            verdict.reason = "truncated";
            return verdict;
        }
        const uint32_t chunk = read_u32(chunk_head + 4);
        const std::uint64_t payload = off + 8;
        if (!chunk_fits(payload, chunk, limit) || !chunk_fits(payload, chunk, size)) {
            verdict.reason = "truncated";
            verdict.data_bytes = chunk;
            return verdict;
        }
        if (std::memcmp(chunk_head, "fmt ", 4) == 0) {
            if (saw_fmt) {
                verdict.reason = "duplicate";
                return verdict;
            }
            if (chunk < 16) {
                verdict.reason = "fmt";
                return verdict;
            }
            uint8_t fmt[16];
            if (!read_exact(in, fmt, 16)) {
                verdict.reason = "truncated";
                return verdict;
            }
            if (!take_fmt(verdict, fmt))
                return verdict;
            saw_fmt = true;
        } else if (std::memcmp(chunk_head, "data", 4) == 0) {
            if (saw_data) {
                verdict.reason = "duplicate";
                return verdict;
            }
            if (!saw_fmt) {
                verdict.reason = "data_before_fmt";
                return verdict;
            }
            const uint32_t align = static_cast<uint32_t>(verdict.channels) * 2u;
            if (align == 0 || chunk % align != 0) {
                verdict.reason = "block_align";
                return verdict;
            }
            verdict.data_bytes = chunk;
            saw_data = true;
        }
        off = payload + static_cast<std::uint64_t>(chunk) + (chunk & 1u);
    }
    if (off != limit) {
        verdict.reason = "trailing";
        return verdict;
    }
    if (!saw_fmt || !saw_data) {
        verdict.reason = "missing_chunk";
        return verdict;
    }
    if (verdict.data_bytes == 0) {
        verdict.reason = "empty";
        return verdict;
    }
    verdict.ok = true;
    verdict.reason = "ok";
    return verdict;
}

namespace {

std::atomic<uint32_t> g_clip_seq{1};

bool create_exclusive(const std::filesystem::path& path)
{
#if defined(_WIN32)
    FILE* file = nullptr;
    if (_wfopen_s(&file, path.wstring().c_str(), L"wbx") != 0 || !file)
        return false;
    std::fclose(file);
    return true;
#else
    FILE* file = std::fopen(path.string().c_str(), "wbx");
    if (!file)
        return false;
    std::fclose(file);
    return true;
#endif
}

} // namespace

ClipSink::ClipSink(Config config, std::filesystem::path directory)
    : station_(std::move(config))
    , directory_(std::move(directory))
{
    std::error_code created;
    std::filesystem::create_directories(directory_, created);
    std::ostringstream line;
    line << "monitor sink record=" << (station_.config().record ? 1 : 0)
         << " alarm=" << (station_.config().alarm ? 1 : 0)
         << " dir=" << directory_.string();
    if (created)
        line << " fault=directory";
    pm::audio::log::info(line.str());
}

void ClipSink::begin_file(const Event& event)
{
    if (!event.record || open_)
        return;
    const auto stamp = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    std::filesystem::path created;
    for (int attempt = 0; attempt < 16 && created.empty(); ++attempt) {
        const auto name = "take-" + std::to_string(stamp) + "-"
            + std::to_string(g_clip_seq.fetch_add(1)) + ".wav";
        const auto candidate = directory_ / name;
        if (create_exclusive(candidate))
            created = candidate;
    }
    if (created.empty()) {
        write_fault_ = "file_open";
        pm::audio::log::warn("monitor file_open failed " + directory_.string());
        return;
    }
    path_ = created;
    data_bytes_ = 0;
    failed_ = false;
    open_continuation_ = event.continuation;
    open_offset_ms_ = event.trigger_offset_ms;
    open_level_ = event.level_dbfs;
    const int channels = std::max(station_.config().channels, 1);
    const int rate = std::max(station_.config().sample_rate, 1);
    const int64_t frames = static_cast<int64_t>(event.pcm.size() / static_cast<std::size_t>(channels));
    open_start_frame_ = event.at_frame - frames;
    open_trigger_frame_ = open_start_frame_ + (static_cast<int64_t>(event.trigger_offset_ms) * rate) / 1000;
    file_.open(path_, std::ios::binary | std::ios::in | std::ios::out);
    if (!file_) {
        write_fault_ = "file_open";
        pm::audio::log::warn("monitor file_open failed " + path_.string());
        std::error_code removed;
        std::filesystem::remove(path_, removed);
        path_.clear();
        return;
    }
    write_fault_.clear();
    write_wav_header(file_, static_cast<uint32_t>(rate), static_cast<uint16_t>(channels), 0);
    if (!event.pcm.empty())
        append_file(event.pcm.data(), event.pcm.size());
    open_ = file_.is_open() && !failed_;
    if (!open_ && !failed_)
        open_ = file_.good();
    pm::audio::log::info("monitor file_open " + path_.filename().string()
        + " pcm_samples=" + std::to_string(event.pcm.size())
        + " continuation=" + (event.continuation ? "1" : "0"));
}

void ClipSink::append_file(const int16_t* samples, std::size_t count)
{
    if (!file_.is_open() || failed_ || !samples || count == 0)
        return;
    file_.write(reinterpret_cast<const char*>(samples),
                static_cast<std::streamsize>(count * sizeof(int16_t)));
    if (!file_.good()) {
        failed_ = true;
        file_.clear();
        file_.flush();
        std::error_code size_error;
        const auto bytes = std::filesystem::file_size(path_, size_error);
        const uint32_t frame = static_cast<uint32_t>(std::max(station_.config().channels, 1)) * 2u;
        uint32_t payload = 0;
        if (!size_error && bytes > 44)
            payload = static_cast<uint32_t>(bytes - 44);
        if (frame > 0)
            payload -= payload % frame;
        data_bytes_ = payload;
        write_fault_ = "write";
        pm::audio::log::warn("monitor write failed " + path_.filename().string()
            + " kept_bytes=" + std::to_string(data_bytes_));
        return;
    }
    data_bytes_ += static_cast<uint32_t>(count * sizeof(int16_t));
}

std::optional<uint32_t> payload_on_disk(const std::filesystem::path& path, int channels)
{
    std::error_code error;
    const auto bytes = std::filesystem::file_size(path, error);
    if (error)
        return std::nullopt;
    if (bytes <= 44)
        return 0;
    const uint32_t frame = static_cast<uint32_t>(std::max(channels, 1)) * 2u;
    uint32_t payload = static_cast<uint32_t>(bytes - 44);
    if (frame > 0)
        payload -= payload % frame;
    if (bytes != static_cast<std::uintmax_t>(44) + payload) {
        std::filesystem::resize_file(path, static_cast<std::uintmax_t>(44) + payload, error);
        if (error)
            return std::nullopt;
    }
    return payload;
}

void ClipSink::finish_file(Pump& pump)
{
    if (path_.empty())
        return;
    if (file_.is_open()) {
        file_.flush();
        const bool flush_ok = static_cast<bool>(file_);
        file_.close();
        if (!flush_ok || file_.fail())
            failed_ = true;
    }
    open_ = false;
    if (!path_.empty()) {
        const auto on_disk = payload_on_disk(path_, station_.config().channels);
        if (!on_disk) {
            write_fault_ = "write";
            if (pump.fault.empty())
                pump.fault = "write";
            pm::audio::log::warn("monitor file_size failed " + path_.string());
            path_.clear();
            data_bytes_ = 0;
            failed_ = false;
            return;
        }
        if (*on_disk != data_bytes_)
            failed_ = true;
        data_bytes_ = *on_disk;
    }
    if (data_bytes_ == 0) {
        const bool write_failed = failed_;
        drop_file();
        if (pump.fault.empty())
            pump.fault = write_failed ? "write" : "empty";
        return;
    }
    const auto finished = path_;
    const auto bytes = data_bytes_;
    const bool partial = failed_;
    std::fstream fix(finished, std::ios::in | std::ios::out | std::ios::binary);
    bool header_ok = static_cast<bool>(fix);
    if (header_ok) {
        const auto rate = static_cast<uint32_t>(station_.config().sample_rate);
        const auto channels = static_cast<uint16_t>(station_.config().channels);
        write_wav_header(fix, rate, channels, bytes);
        fix.flush();
        header_ok = static_cast<bool>(fix);
        fix.close();
        header_ok = header_ok && static_cast<bool>(fix);
    }
    path_.clear();
    data_bytes_ = 0;
    failed_ = false;
    if (!header_ok) {
        write_fault_ = "header";
        pump.fault = "header";
        pm::audio::log::warn("monitor file_close failed " + finished.string());
        return;
    }
    const WavVerdict verdict = wav_pcm16_file(finished);
    if (!verdict.ok) {
        write_fault_ = "header";
        pump.fault = "header";
        pm::audio::log::warn("monitor file_close invalid " + finished.filename().string()
            + " reason=" + verdict.reason);
        return;
    }
    ClosedClip clip;
    clip.path = finished.string();
    clip.start_frame = open_start_frame_;
    clip.trigger_frame = open_trigger_frame_;
    const int channels = std::max(station_.config().channels, 1);
    const int rate = std::max(station_.config().sample_rate, 1);
    const int64_t payload_frames = static_cast<int64_t>(bytes / (static_cast<uint32_t>(channels) * 2u));
    clip.end_frame = open_start_frame_ + payload_frames;
    clip.level_dbfs = open_level_;
    clip.duration_ms = static_cast<int>((payload_frames * 1000) / rate);
    clip.trigger_offset_ms = open_offset_ms_;
    clip.continuation = open_continuation_;
    clip.partial = partial;
    pm::audio::log::info("monitor file_close " + finished.filename().string()
        + " bytes=" + std::to_string(bytes)
        + " partial=" + (partial ? "1" : "0")
        + " continuation=" + (clip.continuation ? "1" : "0"));
    pump.closed.push_back(std::move(clip));
}

void ClipSink::drop_file()
{
    if (file_.is_open())
        file_.close();
    open_ = false;
    failed_ = false;
    data_bytes_ = 0;
    if (path_.empty())
        return;
    const auto dropped = path_;
    path_.clear();
    std::error_code removed;
    std::filesystem::remove(dropped, removed);
    pm::audio::log::info("monitor file_drop " + dropped.filename().string());
}

Pump ClipSink::apply(const std::vector<Event>& events, int samples)
{
    Pump pump;
    pump.samples = samples;
    pump.phase = station_.phase() == Phase::Recording ? "recording" : "waiting";
    pump.level_dbfs = station_.level_dbfs();
    for (const Event& event : events) {
        if (pump.fault.empty() && !write_fault_.empty())
            pump.fault = write_fault_;
        if (event.kind == EventKind::Alarm)
            pump.alarm = true;
        else if (event.kind == EventKind::ClipOpen) {
            if (!event.continuation)
                pump.started = true;
            begin_file(event);
        } else if (event.kind == EventKind::ClipPcm)
            append_file(event.pcm.data(), event.pcm.size());
        else if (event.kind == EventKind::ClipClose)
            finish_file(pump);
    }
    if (pump.fault.empty() && !write_fault_.empty())
        pump.fault = write_fault_;
    return pump;
}

Pump ClipSink::push(const int16_t* samples, std::size_t count)
{
    if (!pcm_ok(station_.config())) {
        Pump rejected;
        rejected.fault = "unsupported_format";
        rejected.phase = "waiting";
        rejected.level_dbfs = k_floor_db;
        return rejected;
    }
    return apply(station_.push(samples, count), static_cast<int>(count));
}

Pump ClipSink::disarm()
{
    return apply(station_.disarm(), 0);
}

void Station::set_start_dbfs(int db) noexcept
{
    const int next = clamp_int(db, -60, -5);
    if (next == cfg_.start_dbfs)
        return;
    cfg_.start_dbfs = next;
    if (phase_ == Phase::Waiting)
        reset_attack();
}

void Station::set_max_clip_ms(int ms) noexcept
{
    int next = clamp_int(ms, 5000, 8 * 60 * 60 * 1000);
    const int span = cfg_.pre_roll_ms + cfg_.attack_ms + cfg_.window_ms;
    if (next < span)
        next = span;
    cfg_.max_clip_ms = next;
}

void Station::set_record(bool on) noexcept
{
    if (on == cfg_.record)
        return;
    cfg_.record = on;
    if (!on || !ring_.empty() || !pcm_ok(cfg_))
        return;
    const int64_t window = std::max<int64_t>(ms_to_frames(cfg_.window_ms), 1);
    int64_t span = ms_to_frames(cfg_.attack_ms) + ms_to_frames(k_gap_total_ms);
    span = ((span + window - 1) / window) * window;
    const int64_t frames = ms_to_frames(cfg_.pre_roll_ms) + span;
    const std::size_t cap = static_cast<std::size_t>(frames) * static_cast<std::size_t>(cfg_.channels);
    ring_.assign(cap, 0);
    ring_pos_ = 0;
    ring_count_ = 0;
}

void ClipSink::set_start_dbfs(int db) noexcept
{
    station_.set_start_dbfs(db);
}

void ClipSink::set_max_clip_ms(int ms) noexcept
{
    station_.set_max_clip_ms(ms);
}

void ClipSink::set_record(bool on) noexcept
{
    station_.set_record(on);
}

std::vector<std::string> retention_candidates(const std::vector<ClipNote>& notes, RetentionQuery query)
{
    const int days = clamp_int(query.retention_days, 1, 365);
    const int64_t keep_ms = static_cast<int64_t>(days) * 86400000LL;
    struct Row {
        std::string id;
        int64_t started_ms = 0;
        uint64_t bytes = 0;
        bool expired = false;
    };
    std::vector<Row> rows;
    for (const ClipNote& note : notes) {
        if (note.kind != "sound_event" || note.pinned || note.id.empty())
            continue;
        Row row;
        row.id = note.id;
        row.started_ms = note.started_ms;
        row.bytes = note.bytes;
        row.expired = note.started_ms + keep_ms <= query.now_ms;
        rows.push_back(std::move(row));
    }
    std::stable_sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) {
        if (a.started_ms != b.started_ms)
            return a.started_ms < b.started_ms;
        return a.id < b.id;
    });

    std::vector<std::string> drop;
    uint64_t remaining = 0;
    for (const Row& row : rows) {
        if (row.expired)
            drop.push_back(row.id);
        else
            remaining += row.bytes;
    }
    for (const Row& row : rows) {
        if (row.expired || remaining <= query.budget_bytes)
            continue;
        drop.push_back(row.id);
        if (remaining >= row.bytes)
            remaining -= row.bytes;
        else
            remaining = 0;
    }
    return drop;
}

namespace {

struct SinkGuard {
    pm::audio::log::SinkFn sink;
    pm::audio::log::EnabledFn enabled;
    SinkGuard()
        : sink(pm::audio::log::sink())
        , enabled(pm::audio::log::enabled_fn())
    {
    }
    ~SinkGuard()
    {
        pm::audio::log::set_sink(sink);
        pm::audio::log::set_enabled(enabled);
    }
};

struct Check {
    int count = 0;
    std::string detail;

    void expect(bool cond, const char* name)
    {
        ++count;
        if (!cond && detail.empty())
            detail = name;
    }
};

std::filesystem::path fresh_dir(const char* name)
{
    static std::atomic<int> seq{0};
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    return std::filesystem::temp_directory_path()
        / ("pm-monitor-" + std::string(name) + "-" + std::to_string(seq.fetch_add(1)) + "-" + std::to_string(stamp));
}

std::vector<int16_t> tone(int samples, int16_t value)
{
    return std::vector<int16_t>(static_cast<std::size_t>(samples), value);
}

int count_value(const std::vector<Event>& events, int16_t value)
{
    int n = 0;
    for (const Event& ev : events) {
        for (int16_t sample : ev.pcm) {
            if (sample == value)
                ++n;
        }
    }
    return n;
}

int count_kind(const std::vector<Event>& events, EventKind kind)
{
    int n = 0;
    for (const Event& ev : events)
        if (ev.kind == kind)
            ++n;
    return n;
}

Config test_config()
{
    Config cfg;
    cfg.sample_rate = 16000;
    cfg.channels = 1;
    cfg.start_dbfs = -35;
    cfg.release_offset_db = 10;
    cfg.attack_ms = 60;
    cfg.pre_roll_ms = 100;
    cfg.post_roll_ms = 40;
    cfg.max_clip_ms = 5000;
    cfg.window_ms = 20;
    cfg.record = true;
    cfg.alarm = true;
    return cfg;
}

void put_u16(std::vector<uint8_t>& out, uint16_t value)
{
    out.push_back(static_cast<uint8_t>(value & 0xff));
    out.push_back(static_cast<uint8_t>((value >> 8) & 0xff));
}

void put_u32(std::vector<uint8_t>& out, uint32_t value)
{
    out.push_back(static_cast<uint8_t>(value & 0xff));
    out.push_back(static_cast<uint8_t>((value >> 8) & 0xff));
    out.push_back(static_cast<uint8_t>((value >> 16) & 0xff));
    out.push_back(static_cast<uint8_t>((value >> 24) & 0xff));
}

std::string* g_log_lines = nullptr;

void capture_log(pm::audio::log::Level, const std::string& message)
{
    if (!g_log_lines)
        return;
    g_log_lines->append(message);
    g_log_lines->push_back('\n');
}

bool capture_enabled(pm::audio::log::Level)
{
    return true;
}

std::vector<uint8_t> pcm_wav(uint32_t rate, uint16_t channels, const std::vector<int16_t>& pcm)
{
    const uint32_t data_bytes = static_cast<uint32_t>(pcm.size() * 2);
    const uint32_t riff = 36 + data_bytes;
    std::vector<uint8_t> out;
    out.insert(out.end(), {'R', 'I', 'F', 'F'});
    put_u32(out, riff);
    out.insert(out.end(), {'W', 'A', 'V', 'E', 'f', 'm', 't', ' '});
    put_u32(out, 16);
    put_u16(out, 1);
    put_u16(out, channels);
    put_u32(out, rate);
    put_u32(out, rate * channels * 2);
    put_u16(out, static_cast<uint16_t>(channels * 2));
    put_u16(out, 16);
    out.insert(out.end(), {'d', 'a', 't', 'a'});
    put_u32(out, data_bytes);
    for (int16_t sample : pcm) {
        put_u16(out, static_cast<uint16_t>(sample));
    }
    return out;
}

} // namespace

SelfTestReport run_selftest()
{
    Check check;
    const double full = window_rms_dbfs(tone(320, 32767).data(), 320, 1);
    const double silent = window_rms_dbfs(tone(320, 0).data(), 320, 1);
    const double known = window_rms_dbfs(tone(320, 583).data(), 320, 1);
    const double expect_known = 20.0 * std::log10(583.0 / 32768.0);
    check.expect(full > -0.1 && full <= 0.0, "full scale is about 0 dBFS");
    check.expect(silent == -120.0, "silence is the floor");
    check.expect(std::fabs(known - expect_known) < 0.05, "a constant window matches 20 log10");
    check.expect(window_rms_dbfs(nullptr, 0, 1) == -120.0, "an empty window is the floor");

    std::vector<int16_t> stereo(640, 0);
    for (std::size_t i = 0; i < stereo.size(); i += 2)
        stereo[i] = 8000;
    const double louder = window_rms_dbfs(stereo.data(), stereo.size(), 2);
    const double left = window_rms_dbfs(tone(320, 8000).data(), 320, 1);
    check.expect(std::fabs(louder - left) < 0.05, "stereo uses the louder channel");

    {
        Config cfg = test_config();
        Station station(cfg);
        const auto quiet = tone(320 * 2, 80);
        station.push(quiet.data(), quiet.size());
        check.expect(station.phase() == Phase::Waiting, "a quiet stretch stays waiting");
        check.expect(station.ring_ms() == 40, "the ring reports a partial fill");
    }

    {
        Config cfg = test_config();
        Station station(cfg);
        std::vector<int16_t> pcm = tone(1600, 7);
        auto loud = tone(960, 9000);
        pcm.insert(pcm.end(), loud.begin(), loud.end());
        auto extra = tone(320, 9000);
        pcm.insert(pcm.end(), extra.begin(), extra.end());
        const auto events = station.push(pcm.data(), pcm.size());
        check.expect(count_kind(events, EventKind::ClipOpen) == 1, "one attack opens one clip");
        check.expect(count_value(events, 7) == 1600, "pre-roll is written once");
        check.expect(count_value(events, 9000) == 960 + 320, "the attack and the next window are written once");
        check.expect(station.phase() == Phase::Recording, "a held sound stays recording");
        bool offset = false;
        for (const Event& ev : events) {
            if (ev.kind == EventKind::ClipOpen)
                offset = ev.trigger_offset_ms == 100;
        }
        check.expect(offset, "the trigger sits after the stored pre-roll");
    }

    {
        Config cfg = test_config();
        Station station(cfg);
        std::vector<int16_t> pcm = tone(320, 9000);
        auto gap = tone(320, 80);
        pcm.insert(pcm.end(), gap.begin(), gap.end());
        auto again = tone(320, 9000);
        pcm.insert(pcm.end(), again.begin(), again.end());
        const auto events = station.push(pcm.data(), pcm.size());
        check.expect(count_kind(events, EventKind::ClipOpen) == 0, "a broken attack does not open a clip");
    }

    {
        Config cfg = test_config();
        cfg.post_roll_ms = 40;
        Station station(cfg);
        std::vector<int16_t> pcm = tone(1600, 7);
        auto loud = tone(960, 9000);
        pcm.insert(pcm.end(), loud.begin(), loud.end());
        auto hush = tone(320, 80);
        pcm.insert(pcm.end(), hush.begin(), hush.end());
        auto back = tone(320, 9000);
        pcm.insert(pcm.end(), back.begin(), back.end());
        auto done = tone(640, 80);
        pcm.insert(pcm.end(), done.begin(), done.end());
        const auto events = station.push(pcm.data(), pcm.size());
        check.expect(count_kind(events, EventKind::ClipClose) == 1, "post-roll closes one clip");
        check.expect(station.phase() == Phase::Waiting, "post-roll returns to waiting");
        check.expect(count_value(events, 9000) == 960 + 320, "a loud return during post-roll stays in the clip");
    }

    {
        Config cfg = test_config();
        cfg.pre_roll_ms = 100;
        cfg.attack_ms = 60;
        cfg.max_clip_ms = 5000;
        cfg.post_roll_ms = 30000;
        Station station(cfg);
        std::vector<int16_t> pcm = tone(1600, 7);
        const int rotate_windows = (5000 - 160) / 20;
        auto loud = tone(960 + rotate_windows * 320, 9000);
        pcm.insert(pcm.end(), loud.begin(), loud.end());
        const auto events = station.push(pcm.data(), pcm.size());
        int opens = 0;
        int continuations = 0;
        int first_pcm = -1;
        for (const Event& ev : events) {
            if (ev.kind != EventKind::ClipOpen)
                continue;
            if (opens == 0)
                first_pcm = static_cast<int>(ev.pcm.size());
            if (ev.continuation)
                ++continuations;
            ++opens;
        }
        check.expect(opens >= 2, "a maximum rotates to a new clip");
        check.expect(continuations >= 1, "the next clip is a continuation");
        check.expect(first_pcm == 1600 + 960, "the first clip keeps its own pre-roll");
        check.expect(count_value(events, 7) == 1600, "rotation does not copy the pre-roll again");
        check.expect(count_kind(events, EventKind::Alarm) == 1, "rotation keeps a single alarm");
    }

    {
        Config cfg = test_config();
        cfg.pre_roll_ms = 100;
        cfg.attack_ms = 60;
        cfg.post_roll_ms = 40;
        cfg.max_clip_ms = 5000;
        Station station(cfg);
        std::vector<int16_t> pcm = tone(1600, 7);
        // 240 loud windows leave the clip one window short of the maximum.
        // Two quiet windows then cross it. The quiet count must survive that rotation.
        auto loud = tone(960 + 240 * 320, 9000);
        pcm.insert(pcm.end(), loud.begin(), loud.end());
        auto quiet = tone(640, 1);
        pcm.insert(pcm.end(), quiet.begin(), quiet.end());
        const auto events = station.push(pcm.data(), pcm.size());
        int continuations = 0;
        for (const Event& ev : events) {
            if (ev.kind == EventKind::ClipOpen && ev.continuation)
                ++continuations;
        }
        check.expect(continuations == 1, "a quiet window at the limit still rotates");
        check.expect(count_kind(events, EventKind::Alarm) == 1, "post-roll rotation does not raise another alarm");
        check.expect(station.phase() == Phase::Waiting, "the quiet count survives rotation and finishes the event");
    }

    {
        Config cfg = test_config();
        cfg.pre_roll_ms = 100;
        cfg.attack_ms = 60;
        cfg.post_roll_ms = 5000;
        cfg.max_clip_ms = 5000;
        Station station(cfg);
        std::vector<int16_t> pcm = tone(1600, 7);
        auto loud = tone(960 + 241 * 320, 9000);
        pcm.insert(pcm.end(), loud.begin(), loud.end());
        auto held = tone(320, 328);
        pcm.insert(pcm.end(), held.begin(), held.end());
        const auto events = station.push(pcm.data(), pcm.size());
        int continuations = 0;
        for (const Event& ev : events) {
            if (ev.kind == EventKind::ClipOpen && ev.continuation)
                ++continuations;
        }
        check.expect(continuations == 1, "a sound inside the release band still rotates");
        check.expect(count_kind(events, EventKind::Alarm) == 1, "the release band does not raise another alarm");
        check.expect(station.phase() == Phase::Recording, "rotation leaves the sound event open");
    }

    {
        Config cfg = test_config();
        Station station(cfg);
        const auto warm = tone(320, 9000);
        const auto early = station.push(warm.data(), warm.size());
        check.expect(count_kind(early, EventKind::ClipOpen) == 0, "disarm is still inside the attack");
        const auto dropped = station.disarm();
        check.expect(count_kind(dropped, EventKind::Discard) == 1, "disarm during the attack discards it");
        check.expect(count_kind(dropped, EventKind::ClipOpen) == 0, "a discarded attack writes no clip");
        check.expect(station.phase() == Phase::Waiting, "disarm leaves the station waiting");
        const auto again = station.disarm();
        check.expect(count_kind(again, EventKind::Discard) == 0, "a second disarm does not discard again");
    }

    {
        Config cfg = test_config();
        Station station(cfg);
        const auto marker = tone(1600, 7);
        station.push(marker.data(), marker.size());
        station.disarm();
        std::vector<int16_t> pcm = tone(1600, 3);
        auto loud = tone(960, 9000);
        pcm.insert(pcm.end(), loud.begin(), loud.end());
        const auto events = station.push(pcm.data(), pcm.size());
        check.expect(count_value(events, 7) == 0, "disarm forgets audio from before it");
    }

    {
        Config cfg = test_config();
        cfg.record = false;
        cfg.alarm = true;
        Station station(cfg);
        std::vector<int16_t> pcm = tone(1600 + 960, 9000);
        const auto events = station.push(pcm.data(), pcm.size());
        check.expect(count_kind(events, EventKind::Alarm) == 1, "an alarm is independent of recording");
        check.expect(count_value(events, 9000) == 0, "alarm without record writes no samples");
        check.expect(station.ring_ms() == 0, "alarm without record keeps no pre-roll");
    }

    {
        Config cfg = test_config();
        cfg.record = true;
        cfg.alarm = false;
        Station station(cfg);
        std::vector<int16_t> pcm = tone(1600 + 960, 9000);
        const auto events = station.push(pcm.data(), pcm.size());
        check.expect(count_kind(events, EventKind::Alarm) == 0, "record without an alarm stays quiet");
        check.expect(count_kind(events, EventKind::ClipOpen) == 1, "record still opens a clip");
        check.expect(count_value(events, 9000) > 0, "record keeps the samples");
    }

    {
        Config cfg = test_config();
        cfg.record = false;
        cfg.alarm = false;
        Station station(cfg);
        std::vector<int16_t> pcm = tone(1600 + 960, 9000);
        const auto events = station.push(pcm.data(), pcm.size());
        check.expect(count_kind(events, EventKind::Alarm) == 0, "both outputs off raises no alarm");
        check.expect(count_value(events, 9000) == 0, "both outputs off writes no samples");
        check.expect(station.phase() == Phase::Recording, "the detector still tracks the sound");
    }

    {
        std::string lines;
        SinkGuard guard;
        g_log_lines = &lines;
        pm::audio::log::set_enabled(&capture_enabled);
        pm::audio::log::set_sink(&capture_log);
        Config cfg = test_config();
        Station station(cfg);
        const auto warm = tone(320, 9000);
        station.push(warm.data(), warm.size());
        station.disarm();
        check.expect(lines.find("monitor ready") != std::string::npos, "ready is logged");
        check.expect(lines.find("monitor attack") != std::string::npos, "attack is logged");
        check.expect(lines.find("monitor discard") != std::string::npos, "discard is logged");
        check.expect(lines.find("frame=") != std::string::npos, "a log line carries the frame counter");
        check.expect(lines.find("record=") != std::string::npos, "a log line carries the record flag");
        check.expect(lines.find("alarm=") != std::string::npos, "a log line carries the alarm flag");
        g_log_lines = nullptr;
    }

    {
        const auto wav = pcm_wav(16000, 1, tone(32, 1));
        const WavVerdict ok = wav_pcm16(wav.data(), wav.size());
        check.expect(ok.ok && ok.data_bytes == 64 && ok.sample_rate == 16000, "a matching wav is accepted");
        const WavVerdict cut = wav_pcm16(wav.data(), wav.size() - 4);
        check.expect(!cut.ok && (cut.reason == "truncated" || cut.reason == "riff_size"), "a short wav is rejected");
        std::vector<uint8_t> odd = wav;
        odd[40] = 1;
        const WavVerdict align = wav_pcm16(odd.data(), odd.size());
        check.expect(!align.ok, "a chunk that is not a whole frame is rejected");
    }

    {
        const int64_t now = 10LL * 86400000LL;
        std::vector<ClipNote> notes = {
            {"ordinary", "recording", false, now, 100},
            {"pinned", "sound_event", true, 0, 999999},
            {"old", "sound_event", false, now - 8LL * 86400000LL, 10},
            {"young-a", "sound_event", false, now - 1000, 400},
            {"young-b", "sound_event", false, now - 500, 400},
        };
        RetentionQuery query;
        query.now_ms = now;
        query.retention_days = 7;
        query.budget_bytes = 500;
        const auto drop = retention_candidates(notes, query);
        auto has = [&](const char* id) {
            return std::find(drop.begin(), drop.end(), id) != drop.end();
        };
        check.expect(has("old"), "an expired sound event is listed");
        check.expect(has("young-a"), "the oldest clip over the budget is listed");
        check.expect(!has("young-b"), "a clip that fits after the drop stays");
        check.expect(!has("ordinary"), "an ordinary recording is not listed");
        check.expect(!has("pinned"), "a pinned clip is not listed");
    }

    {
        const auto dir = fresh_dir("clips");
        std::filesystem::remove_all(dir);
        Config cfg = test_config();
        cfg.record = true;
        cfg.alarm = false;
        ClipSink sink(cfg, dir);
        std::vector<int16_t> pcm = tone(1600, 7);
        auto loud = tone(960, 9000);
        pcm.insert(pcm.end(), loud.begin(), loud.end());
        sink.push(pcm.data(), pcm.size());
        const Pump done = sink.disarm();
        check.expect(done.closed.size() == 1, "record writes one clip");
        if (!done.closed.empty()) {
            const auto first = done.closed[0].path;
            const auto bytes = std::filesystem::file_size(first);
            const WavVerdict file = wav_pcm16_file(first);
            check.expect(file.ok && file.data_bytes == (1600 + 960) * 2, "the clip header matches the file");
            sink.push(pcm.data(), pcm.size());
            const Pump next = sink.disarm();
            check.expect(next.closed.size() == 1, "a later sound writes its own clip");
            if (!next.closed.empty()) {
                check.expect(next.closed[0].path != first, "the next clip has its own name");
                check.expect(std::filesystem::file_size(first) == bytes, "the next clip does not overwrite the first");
            }
        }
        std::filesystem::remove_all(dir);
    }

    {
        const auto dir = fresh_dir("alarm");
        std::filesystem::remove_all(dir);
        Config cfg = test_config();
        cfg.record = false;
        cfg.alarm = true;
        ClipSink sink(cfg, dir);
        std::vector<int16_t> pcm = tone(1600 + 960, 9000);
        const Pump heard = sink.push(pcm.data(), pcm.size());
        check.expect(heard.alarm, "the writer reports an alarm");
        sink.disarm();
        int wavs = 0;
        if (std::filesystem::exists(dir)) {
            for (const auto& entry : std::filesystem::directory_iterator(dir)) {
                if (entry.path().extension() == ".wav")
                    ++wavs;
            }
        }
        check.expect(wavs == 0, "alarm without record writes no file");
        std::filesystem::remove_all(dir);
    }

    {
        const auto dir = fresh_dir("discard");
        std::filesystem::remove_all(dir);
        Config cfg = test_config();
        cfg.record = true;
        ClipSink sink(cfg, dir);
        const auto warm = tone(320, 9000);
        sink.push(warm.data(), warm.size());
        const Pump dropped = sink.disarm();
        check.expect(dropped.closed.empty(), "disarm during the attack leaves no file");
        std::filesystem::remove_all(dir);
    }

    {
        const auto dir = fresh_dir("keep");
        std::filesystem::remove_all(dir);
        Config cfg = test_config();
        cfg.record = true;
        cfg.alarm = false;
        ClipSink sink(cfg, dir);
        std::vector<int16_t> pcm = tone(1600, 7);
        auto loud = tone(960, 9000);
        pcm.insert(pcm.end(), loud.begin(), loud.end());
        sink.push(pcm.data(), pcm.size());
        const Pump done = sink.disarm();
        check.expect(done.closed.size() == 1, "the finished clip is reported");
        if (!done.closed.empty()) {
            const auto saved = done.closed[0].path;
            const auto bytes = std::filesystem::file_size(saved);
            const auto nudge = tone(320, 9000);
            sink.push(nudge.data(), nudge.size());
            sink.disarm();
            check.expect(std::filesystem::is_regular_file(saved), "a later disarm leaves the finished clip");
            check.expect(std::filesystem::file_size(saved) == bytes, "a later disarm does not rewrite the finished clip");
            const WavVerdict file = wav_pcm16_file(saved);
            check.expect(file.ok, "the finished clip still validates");
        }
        std::filesystem::remove_all(dir);
    }

    {
        std::vector<uint8_t> past = pcm_wav(16000, 1, tone(8, 1));
        const uint32_t claimed = 100;
        past[4] = 38;
        past[5] = 0;
        past[6] = 0;
        past[7] = 0;
        past[40] = static_cast<uint8_t>(claimed & 0xff);
        past.resize(44 + claimed, 0);
        const WavVerdict over = wav_pcm16(past.data(), past.size());
        check.expect(!over.ok && over.reason == "truncated", "a chunk past the RIFF boundary is rejected");
        auto silent_rate = pcm_wav(16000, 1, tone(8, 1));
        silent_rate[24] = 0;
        silent_rate[25] = 0;
        silent_rate[26] = 0;
        silent_rate[27] = 0;
        const WavVerdict rate = wav_pcm16(silent_rate.data(), silent_rate.size());
        check.expect(!rate.ok, "a zero sample rate is rejected");
    }

    {
        Config cfg = test_config();
        Station station(cfg);
        std::vector<int16_t> pcm = tone(1600, 7);
        for (int burst = 0; burst < 3; ++burst) {
            auto loud = tone(320, 9000);
            pcm.insert(pcm.end(), loud.begin(), loud.end());
            if (burst < 2) {
                auto dip = tone(320, 80);
                pcm.insert(pcm.end(), dip.begin(), dip.end());
            }
        }
        const auto events = station.push(pcm.data(), pcm.size());
        check.expect(count_kind(events, EventKind::ClipOpen) == 1, "a short dip still opens one clip");
        check.expect(count_value(events, 7) == 1600, "a short dip keeps the pre-roll");
        bool offset = false;
        for (const Event& ev : events) {
            if (ev.kind == EventKind::ClipOpen)
                offset = ev.trigger_offset_ms == 100;
        }
        check.expect(offset, "a short dip leaves the onset after the pre-roll");
    }

    {
        Config cfg = test_config();
        Station station(cfg);
        std::vector<int16_t> pcm = tone(640, 9000);
        auto gap = tone(1280, 80);
        pcm.insert(pcm.end(), gap.begin(), gap.end());
        auto again = tone(640, 9000);
        pcm.insert(pcm.end(), again.begin(), again.end());
        const auto events = station.push(pcm.data(), pcm.size());
        check.expect(count_kind(events, EventKind::ClipOpen) == 0, "an 80 ms gap resets the attack");
    }

    {
        Config cfg = test_config();
        Station station(cfg);
        std::vector<int16_t> pcm;
        for (int burst = 0; burst < 6; ++burst) {
            auto loud = tone(320, 9000);
            auto quiet = tone(1600, 80);
            pcm.insert(pcm.end(), loud.begin(), loud.end());
            pcm.insert(pcm.end(), quiet.begin(), quiet.end());
        }
        const auto events = station.push(pcm.data(), pcm.size());
        check.expect(count_kind(events, EventKind::ClipOpen) == 0, "repeated bursts do not add up to an attack");
    }

    {
        Config cfg = test_config();
        Station station(cfg);
        station.push(tone(320, 9000).data(), 320);
        station.set_start_dbfs(-20);
        const auto events = station.push(tone(640, 9000).data(), 640);
        check.expect(count_kind(events, EventKind::ClipOpen) == 0, "a new threshold starts the attack again");
    }

    {
        Config cfg = test_config();
        cfg.record = false;
        Station station(cfg);
        check.expect(station.ring_ms() == 0, "alarm-only starts with no ring");
        station.set_record(true);
        check.expect(station.config().record, "record can be turned on while waiting");
        check.expect(station.ring_ms() == 0, "a ring enabled mid-wait starts empty");
        station.set_record(false);
        check.expect(!station.config().record, "record can be turned off while waiting");
    }

    {
        Config cfg = test_config();
        cfg.record = false;
        cfg.alarm = true;
        Station station(cfg);
        const auto loud = tone(16000 * 6, 9000);
        const auto events = station.push(loud.data(), loud.size());
        check.expect(count_kind(events, EventKind::Alarm) == 1, "a long alarm-only sound raises one alarm");
        check.expect(count_kind(events, EventKind::ClipOpen) == 1, "a long alarm-only sound does not rotate");
        check.expect(station.phase() == Phase::Recording, "a long alarm-only sound stays open");
    }

    {
        Config cfg = test_config();
        cfg.sample_rate = 96000;
        const auto dir = fresh_dir("rate");
        std::filesystem::remove_all(dir);
        ClipSink sink(cfg, dir);
        const auto pcm = tone(320, 9000);
        const Pump rejected = sink.push(pcm.data(), pcm.size());
        check.expect(rejected.fault == "unsupported_format", "an unsupported rate is rejected");
        check.expect(rejected.samples == 0, "a rejected rate reports no samples");
        std::filesystem::remove_all(dir);
    }

    {
        Config cfg = test_config();
        cfg.channels = -1;
        Station station(cfg);
        const auto pcm = tone(320, 9000);
        const auto events = station.push(pcm.data(), pcm.size());
        check.expect(events.empty(), "a negative channel count is rejected before use");
        const auto dir = fresh_dir("channels");
        std::filesystem::remove_all(dir);
        ClipSink sink(cfg, dir);
        const Pump rejected = sink.push(pcm.data(), pcm.size());
        check.expect(rejected.fault == "unsupported_format", "a negative channel count fails the sink");
        check.expect(rejected.samples == 0, "a negative channel count reports no samples");
        std::filesystem::remove_all(dir);
    }

    {
        const auto missing = payload_on_disk("monitor-missing-size.wav", 1);
        check.expect(!missing.has_value(), "a missing file is not treated as empty");
    }

    {
        Config cfg = test_config();
        cfg.channels = 2;
        const auto dir = fresh_dir("stereo");
        std::filesystem::remove_all(dir);
        ClipSink sink(cfg, dir);
        std::vector<int16_t> pcm;
        auto add = [&](int frames, int16_t value) {
            for (int i = 0; i < frames; ++i) {
                pcm.push_back(value);
                pcm.push_back(value);
            }
        };
        add(1600, 7);
        add(960, 9000);
        sink.push(pcm.data(), pcm.size());
        std::vector<int16_t> odd(1, 9000);
        sink.push(odd.data(), odd.size());
        const Pump done = sink.disarm();
        check.expect(done.closed.size() == 1, "a stereo disarm still closes the clip");
        if (!done.closed.empty()) {
            const WavVerdict file = wav_pcm16_file(done.closed[0].path);
            check.expect(file.ok && file.data_bytes % 4 == 0, "a stereo disarm keeps whole frames");
        }
        std::filesystem::remove_all(dir);
    }

    SelfTestReport report;
    report.ok = check.detail.empty();
    report.detail = report.ok ? "ok" : check.detail;
    return report;
}

} // namespace pm::audio::monitor

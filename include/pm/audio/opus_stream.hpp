#pragma once

// 20 ms Opus packets on the LAN audio routes. The rings, the monitor, and the
// speakers stay PCM16. A missing or short packet is a fault, not a quiet frame.

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace pm::audio::opus_stream {

inline constexpr int k_frame_ms = 20;
inline constexpr int k_max_packet = 1275;
inline constexpr int k_voice_bitrate = 24000;
inline constexpr int k_stereo_bitrate = 64000;

/// 8000, 12000, 16000, 24000, or 48000. Opus rejects anything else.
bool rate_ok(int sample_rate);

/// Samples per channel in one 20 ms frame. 0 when the rate is not usable.
int frame_samples(int sample_rate);

class Encoder {
public:
    Encoder();
    ~Encoder();
    Encoder(const Encoder&) = delete;
    Encoder& operator=(const Encoder&) = delete;

    /// `bitrate` 0 picks 24 kbps mono or 64 kbps stereo.
    bool open(int sample_rate, int channels, int bitrate = 0);
    int frame_samples() const;
    int channels() const;

    /// `samples` is interleaved PCM and must be one whole frame. Empty means
    /// the frame was refused. `fault()` says why.
    std::vector<std::uint8_t> encode(const std::int16_t* pcm, std::size_t samples);
    const std::string& fault() const { return fault_; }

private:
    struct Impl;
    Impl* impl_ = nullptr;
    std::string fault_;
};

class Decoder {
public:
    Decoder();
    ~Decoder();
    Decoder(const Decoder&) = delete;
    Decoder& operator=(const Decoder&) = delete;

    bool open(int sample_rate, int channels);
    int frame_samples() const;
    int channels() const;

    /// One packet in, one 20 ms PCM frame out. Empty means the packet was not
    /// a healthy frame. A short or corrupt packet does not become silence.
    std::vector<std::int16_t> decode(const std::uint8_t* packet, std::size_t bytes);
    /// One Opus packet in, however many samples it carries (up to 120 ms).
    /// Live audio uses this. `decode` stays the 20 ms LAN contract.
    std::vector<std::int16_t> decode_flex(const std::uint8_t* packet, std::size_t bytes);
    const std::string& fault() const { return fault_; }

private:
    struct Impl;
    Impl* impl_ = nullptr;
    std::string fault_;
};

/// Two little-endian length bytes, then the packet. A zero length is not written.
void append_packet(std::vector<std::uint8_t>& out, const std::uint8_t* packet, std::size_t bytes);

class PacketReader {
public:
    struct Next {
        bool ready = false;
        bool fault = false;
        std::vector<std::uint8_t> packet;
    };

    void write(const std::uint8_t* data, std::size_t bytes);

    /// `ready` is one whole packet. Neither flag means more bytes are required.
    /// `fault` means the length was 0 or larger than an Opus packet, and the
    /// buffered bytes were dropped.
    Next next();
    /// True when no length or payload is waiting.
    bool idle() const { return buf_.empty(); }

private:
    std::vector<std::uint8_t> buf_;
};

} // namespace pm::audio::opus_stream

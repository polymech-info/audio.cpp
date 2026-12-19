#include "pm/audio/opus_stream.hpp"

#include <opus.h>

#include <utility>

namespace pm::audio::opus_stream {
namespace {

void destroy_encoder(OpusEncoder* enc)
{
    if (enc)
        opus_encoder_destroy(enc);
}

void destroy_decoder(OpusDecoder* dec)
{
    if (dec)
        opus_decoder_destroy(dec);
}

} // namespace

bool rate_ok(int sample_rate)
{
    switch (sample_rate) {
    case 8000:
    case 12000:
    case 16000:
    case 24000:
    case 48000:
        return true;
    default:
        return false;
    }
}

int frame_samples(int sample_rate)
{
    if (!rate_ok(sample_rate))
        return 0;
    return sample_rate * k_frame_ms / 1000;
}

struct Encoder::Impl {
    OpusEncoder* enc = nullptr;
    int rate = 0;
    int channels = 0;
    int frame = 0;
    ~Impl() { destroy_encoder(enc); }
};

struct Decoder::Impl {
    OpusDecoder* dec = nullptr;
    int rate = 0;
    int channels = 0;
    int frame = 0;
    ~Impl() { destroy_decoder(dec); }
};

Encoder::Encoder() = default;
Encoder::~Encoder() { delete impl_; }

bool Encoder::open(int sample_rate, int channels, int bitrate)
{
    delete impl_;
    impl_ = nullptr;
    fault_.clear();
    if (!rate_ok(sample_rate) || (channels != 1 && channels != 2)) {
        fault_ = "format";
        return false;
    }
    int err = OPUS_OK;
    OpusEncoder* enc = opus_encoder_create(sample_rate, channels, OPUS_APPLICATION_AUDIO, &err);
    if (err != OPUS_OK || enc == nullptr) {
        destroy_encoder(enc);
        fault_ = "encode";
        return false;
    }
    const int chosen = bitrate > 0 ? bitrate : (channels == 1 ? k_voice_bitrate : k_stereo_bitrate);
    opus_encoder_ctl(enc, OPUS_SET_BITRATE(chosen));
    auto* impl = new Impl();
    impl->enc = enc;
    impl->rate = sample_rate;
    impl->channels = channels;
    impl->frame = ::pm::audio::opus_stream::frame_samples(sample_rate);
    impl_ = impl;
    return true;
}

int Encoder::frame_samples() const { return impl_ ? impl_->frame : 0; }
int Encoder::channels() const { return impl_ ? impl_->channels : 0; }

std::vector<std::uint8_t> Encoder::encode(const std::int16_t* pcm, std::size_t samples)
{
    fault_.clear();
    if (impl_ == nullptr || pcm == nullptr) {
        fault_ = "encode";
        return {};
    }
    const std::size_t need = static_cast<std::size_t>(impl_->frame) * static_cast<std::size_t>(impl_->channels);
    if (samples != need) {
        fault_ = "short";
        return {};
    }
    std::vector<std::uint8_t> packet(static_cast<std::size_t>(k_max_packet));
    const int wrote = opus_encode(impl_->enc, pcm, impl_->frame, packet.data(), static_cast<opus_int32>(packet.size()));
    if (wrote <= 0) {
        fault_ = "encode";
        return {};
    }
    packet.resize(static_cast<std::size_t>(wrote));
    return packet;
}

std::vector<std::int16_t> Decoder::decode_flex(const std::uint8_t* packet, std::size_t bytes)
{
    fault_.clear();
    if (impl_ == nullptr || packet == nullptr || bytes == 0 || bytes > static_cast<std::size_t>(k_max_packet)) {
        fault_ = "short";
        return {};
    }
    const int max_samples = impl_->rate * 120 / 1000;
    std::vector<std::int16_t> pcm(static_cast<std::size_t>(max_samples) * static_cast<std::size_t>(impl_->channels));
    const int frames = opus_decode(
        impl_->dec, packet, static_cast<opus_int32>(bytes), pcm.data(), max_samples, 0);
    if (frames <= 0) {
        fault_ = "decode";
        return {};
    }
    pcm.resize(static_cast<std::size_t>(frames) * static_cast<std::size_t>(impl_->channels));
    return pcm;
}

Decoder::Decoder() = default;
Decoder::~Decoder() { delete impl_; }

bool Decoder::open(int sample_rate, int channels)
{
    delete impl_;
    impl_ = nullptr;
    fault_.clear();
    if (!rate_ok(sample_rate) || (channels != 1 && channels != 2)) {
        fault_ = "format";
        return false;
    }
    int err = OPUS_OK;
    OpusDecoder* dec = opus_decoder_create(sample_rate, channels, &err);
    if (err != OPUS_OK || dec == nullptr) {
        destroy_decoder(dec);
        fault_ = "decode";
        return false;
    }
    auto* impl = new Impl();
    impl->dec = dec;
    impl->rate = sample_rate;
    impl->channels = channels;
    impl->frame = ::pm::audio::opus_stream::frame_samples(sample_rate);
    impl_ = impl;
    return true;
}

int Decoder::frame_samples() const { return impl_ ? impl_->frame : 0; }
int Decoder::channels() const { return impl_ ? impl_->channels : 0; }

std::vector<std::int16_t> Decoder::decode(const std::uint8_t* packet, std::size_t bytes)
{
    fault_.clear();
    if (impl_ == nullptr || packet == nullptr || bytes == 0 || bytes > static_cast<std::size_t>(k_max_packet)) {
        fault_ = "short";
        return {};
    }
    const int samples = opus_packet_get_nb_samples(packet, static_cast<opus_int32>(bytes), impl_->rate);
    if (samples != impl_->frame) {
        fault_ = "decode";
        return {};
    }
    std::vector<std::int16_t> pcm(static_cast<std::size_t>(impl_->frame) * static_cast<std::size_t>(impl_->channels));
    const int frames = opus_decode(
        impl_->dec, packet, static_cast<opus_int32>(bytes), pcm.data(), impl_->frame, 0);
    if (frames != impl_->frame) {
        fault_ = "decode";
        return {};
    }
    return pcm;
}

void append_packet(std::vector<std::uint8_t>& out, const std::uint8_t* packet, std::size_t bytes)
{
    if (packet == nullptr || bytes == 0 || bytes > static_cast<std::size_t>(k_max_packet))
        return;
    out.push_back(static_cast<std::uint8_t>(bytes & 0xff));
    out.push_back(static_cast<std::uint8_t>((bytes >> 8) & 0xff));
    out.insert(out.end(), packet, packet + bytes);
}

void PacketReader::write(const std::uint8_t* data, std::size_t bytes)
{
    if (data == nullptr || bytes == 0)
        return;
    buf_.insert(buf_.end(), data, data + bytes);
}

PacketReader::Next PacketReader::next()
{
    Next out;
    if (buf_.size() < 2)
        return out;
    const unsigned len = static_cast<unsigned>(buf_[0]) | (static_cast<unsigned>(buf_[1]) << 8);
    if (len == 0 || len > static_cast<unsigned>(k_max_packet)) {
        buf_.clear();
        out.fault = true;
        return out;
    }
    if (buf_.size() < 2 + len)
        return out;
    out.packet.assign(buf_.begin() + 2, buf_.begin() + 2 + static_cast<std::ptrdiff_t>(len));
    buf_.erase(buf_.begin(), buf_.begin() + 2 + static_cast<std::ptrdiff_t>(len));
    out.ready = true;
    return out;
}

} // namespace pm::audio::opus_stream

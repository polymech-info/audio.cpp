#include "pm/audio/decode_pcm.hpp"

#include "pm/audio/text.hpp"

#include "miniaudio.h"

#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <vector>

namespace pm::audio {
namespace {

void put16(char* dst, std::uint16_t value)
{
    dst[0] = static_cast<char>(value & 0xffu);
    dst[1] = static_cast<char>((value >> 8) & 0xffu);
}

void put32(char* dst, std::uint32_t value)
{
    dst[0] = static_cast<char>(value & 0xffu);
    dst[1] = static_cast<char>((value >> 8) & 0xffu);
    dst[2] = static_cast<char>((value >> 16) & 0xffu);
    dst[3] = static_cast<char>((value >> 24) & 0xffu);
}

void write_header(char* hdr, std::uint32_t rate, std::uint16_t channels, std::uint32_t data_bytes)
{
    std::memset(hdr, 0, 44);
    std::memcpy(hdr, "RIFF", 4);
    put32(hdr + 4, 36u + data_bytes);
    std::memcpy(hdr + 8, "WAVE", 4);
    std::memcpy(hdr + 12, "fmt ", 4);
    put32(hdr + 16, 16);
    put16(hdr + 20, 1);
    put16(hdr + 22, channels);
    put32(hdr + 24, rate);
    put32(hdr + 28, rate * channels * 2u);
    put16(hdr + 32, static_cast<std::uint16_t>(channels * 2u));
    put16(hdr + 34, 16);
    std::memcpy(hdr + 36, "data", 4);
    put32(hdr + 40, data_bytes);
}

bool same_path(const std::filesystem::path& a, const std::filesystem::path& b)
{
    std::error_code ec;
    const auto aa = std::filesystem::weakly_canonical(a, ec);
    if (ec)
        return false;
    const auto bb = std::filesystem::weakly_canonical(b, ec);
    if (ec)
        return false;
    return aa == bb;
}

} // namespace

bool decode_edit_wav(const std::string& src, const std::string& dst, std::size_t max_pcm_bytes)
{
    if (src.empty() || dst.empty() || max_pcm_bytes < 4)
        return false;

    const std::filesystem::path in = path_from_utf8(src);
    const std::filesystem::path out = path_from_utf8(dst);
    if (same_path(in, out))
        return false;

    ma_decoder_config cfg = ma_decoder_config_init(ma_format_s16, 0, 0);
    ma_decoder decoder{};
    if (ma_decoder_init_file(src.c_str(), &cfg, &decoder) != MA_SUCCESS)
        return false;
    struct DecoderGuard {
        ma_decoder* decoder;
        ~DecoderGuard() { ma_decoder_uninit(decoder); }
    } decoder_guard{&decoder};

    const auto channels = decoder.outputChannels;
    const auto rate = decoder.outputSampleRate;
    if (channels < 1 || channels > 2 || rate < 8000 || rate > 192000)
        return false;

    ma_uint64 frames = 0;
    if (ma_decoder_get_length_in_pcm_frames(&decoder, &frames) == MA_SUCCESS && frames > 0) {
        const std::size_t frame_bytes = static_cast<std::size_t>(channels) * 2u;
        if (frames > max_pcm_bytes / frame_bytes)
            return false;
    }

    std::error_code ec;
    const auto parent = out.parent_path();
    if (!parent.empty()) {
        std::filesystem::create_directories(parent, ec);
        if (ec)
            return false;
    }

    const auto tmp = out.parent_path()
                     / (out.filename().string() + ".decoding."
                        + std::to_string(reinterpret_cast<std::uintptr_t>(&decoder)));

    std::ofstream file(tmp, std::ios::binary | std::ios::trunc);
    if (!file)
        return false;
    bool keep = false;
    struct FileGuard {
        std::filesystem::path path;
        bool* keep;
        ~FileGuard()
        {
            if (keep && !*keep) {
                std::error_code remove_ec;
                std::filesystem::remove(path, remove_ec);
            }
        }
    } file_guard{tmp, &keep};

    char header[44];
    write_header(header, rate, static_cast<std::uint16_t>(channels), 0);
    file.write(header, 44);
    constexpr ma_uint64 kChunkFrames = 4096;
    std::vector<std::int16_t> chunk(static_cast<std::size_t>(kChunkFrames * channels));
    std::uint64_t written = 0;
    for (;;) {
        ma_uint64 got = 0;
        const ma_result read = ma_decoder_read_pcm_frames(&decoder, chunk.data(), kChunkFrames, &got);
        if (got == 0) {
            if (read != MA_SUCCESS && read != MA_AT_END) {
                file.close();
                return false;
            }
            break;
        }
        const std::uint64_t bytes = got * static_cast<std::uint64_t>(channels) * 2u;
        if (written > max_pcm_bytes || bytes > max_pcm_bytes - written) {
            file.close();
            return false;
        }
        if (written + bytes > 0xffffffffu - 36u) {
            file.close();
            return false;
        }
        file.write(reinterpret_cast<const char*>(chunk.data()), static_cast<std::streamsize>(bytes));
        if (!file) {
            file.close();
            return false;
        }
        written += bytes;
        if (read == MA_AT_END)
            break;
        if (read != MA_SUCCESS) {
            file.close();
            return false;
        }
    }
    if (written < static_cast<std::uint64_t>(channels) * 2u) {
        file.close();
        return false;
    }
    write_header(header, rate, static_cast<std::uint16_t>(channels), static_cast<std::uint32_t>(written));
    file.seekp(0);
    file.write(header, 44);
    file.close();
    if (!file)
        return false;

    std::filesystem::rename(tmp, out, ec);
    if (ec) {
        std::filesystem::remove(tmp, ec);
        return false;
    }
    keep = true;
    return true;
}

} // namespace pm::audio
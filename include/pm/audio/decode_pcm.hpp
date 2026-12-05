#pragma once

#include <cstddef>
#include <string>

namespace pm::audio {

/// Decode [src] to a canonical 16-bit WAV at [dst].
/// Keeps the file's rate and channel count when they are 1 or 2 channels
/// between 8 kHz and 192 kHz. Refuses a payload larger than [max_pcm_bytes]
/// and leaves no [dst] behind. miniaudio reads wav, mp3, flac, and ogg.
bool decode_edit_wav(const std::string& src, const std::string& dst, std::size_t max_pcm_bytes);

} // namespace pm::audio

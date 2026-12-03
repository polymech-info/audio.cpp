#pragma once

#include <cstdint>
#include <string>
#include <vector>

// Batch Scribe. POST /v1/speech-to-text with diarize=true.
// Realtime Scribe does not use this call.

namespace pm::stt {

enum class ElevenBatchAuth {
    XiApiKey,
    Bearer,
};

struct ElevenBatchRequest {
    /// Full URL, for example https://api.elevenlabs.io/v1/speech-to-text
    /// or {proxy}/elevenlabs/v1/speech-to-text.
    std::string url;
    std::string api_key;
    ElevenBatchAuth auth = ElevenBatchAuth::XiApiKey;
    std::string model_id = "scribe_v3";
    bool diarize = true;
};

struct DiarizedWord {
    std::string text;
    std::string speaker;
    std::int64_t t0_ms = 0;
    std::int64_t t1_ms = 0;
    bool event = false;
};

struct SpeakerTurn {
    std::string speaker;
    std::string text;
    std::int64_t t0_ms = 0;
    std::int64_t t1_ms = 0;
};

struct DiarizedTranscript {
    std::string text;
    std::string language;
    std::vector<DiarizedWord> words;
};

/// The convert JSON. Spacing tokens are dropped. Throws std::runtime_error on a bad body.
DiarizedTranscript elevenlabs_parse_transcript(const std::string& body);

/// One turn per run of the same speaker. Audio events stay out of the sentence.
std::vector<SpeakerTurn> elevenlabs_speaker_turns(const DiarizedTranscript& transcript);

/// "speaker_0: …" paragraphs. The plain text when no speaker labels came back.
std::string elevenlabs_speaker_text(const DiarizedTranscript& transcript);

/// Multipart convert. Throws std::runtime_error on transport or HTTP failure.
DiarizedTranscript elevenlabs_batch_transcribe(
    const std::string& audio_path,
    const ElevenBatchRequest& request);

} // namespace pm::stt

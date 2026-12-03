#include "pm/audio/stt/elevenlabs_batch.hpp"

#include <curl/curl.h>
#include <nlohmann/json.hpp>

#include <cmath>
#include <cstring>
#include <fstream>
#include <mutex>
#include <stdexcept>
#include <string>

namespace pm::stt {

namespace {

std::int64_t seconds_to_ms(double seconds)
{
    if (seconds < 0)
        return -1;
    return static_cast<std::int64_t>(std::llround(seconds * 1000.0));
}

void curl_once()
{
    static std::once_flag once;
    std::call_once(once, [] { curl_global_init(CURL_GLOBAL_DEFAULT); });
}

size_t curl_write(void* ptr, size_t size, size_t count, void* user)
{
    auto* out = static_cast<std::string*>(user);
    out->append(static_cast<const char*>(ptr), size * count);
    return size * count;
}

std::string mime_for(const std::string& path, std::string& filename)
{
    filename = "audio.wav";
    const auto slash = path.find_last_of("/\\");
    const std::string base = slash == std::string::npos ? path : path.substr(slash + 1);
    std::string lower = base;
    for (char& ch : lower)
        if (ch >= 'A' && ch <= 'Z')
            ch = static_cast<char>(ch - 'A' + 'a');
    auto hit = [&](const char* ext, const char* type, const char* fallback) {
        const std::size_t n = std::strlen(ext);
        if (lower.size() >= n && lower.compare(lower.size() - n, n, ext) == 0) {
            filename = base.empty() ? fallback : base;
            return type;
        }
        return static_cast<const char*>(nullptr);
    };
    if (const char* type = hit(".mp3", "audio/mpeg", "audio.mp3")) return type;
    if (const char* type = hit(".m4a", "audio/mp4", "audio.m4a")) return type;
    if (const char* type = hit(".flac", "audio/flac", "audio.flac")) return type;
    if (const char* type = hit(".ogg", "audio/ogg", "audio.ogg")) return type;
    if (const char* type = hit(".opus", "audio/ogg", "audio.opus")) return type;
    if (const char* type = hit(".webm", "audio/webm", "audio.webm")) return type;
    if (!base.empty())
        filename = base;
    return "audio/wav";
}

} // namespace

DiarizedTranscript elevenlabs_parse_transcript(const std::string& body)
{
    nlohmann::json json;
    try {
        json = nlohmann::json::parse(body.empty() ? "{}" : body);
    } catch (const std::exception& ex) {
        throw std::runtime_error(std::string("scribe response was not json: ") + ex.what());
    }
    if (json.contains("detail") && !json.contains("text")) {
        const std::string detail = json["detail"].is_string()
            ? json["detail"].get<std::string>()
            : json["detail"].dump();
        throw std::runtime_error("scribe: " + detail.substr(0, 240));
    }
    DiarizedTranscript out;
    out.text = json.value("text", "");
    out.language = json.value("language_code", "");
    if (!json.contains("words") || !json["words"].is_array())
        return out;
    for (const auto& row : json["words"]) {
        if (!row.is_object())
            continue;
        const std::string type = row.value("type", "word");
        if (type == "spacing")
            continue;
        DiarizedWord word;
        word.text = row.value("text", "");
        if (word.text.empty())
            word.text = row.value("word", "");
        if (word.text.empty())
            continue;
        word.event = type == "audio_event";
        if (row.contains("speaker_id") && row["speaker_id"].is_string())
            word.speaker = row["speaker_id"].get<std::string>();
        if (row.contains("start") && row["start"].is_number())
            word.t0_ms = seconds_to_ms(row["start"].get<double>());
        if (row.contains("end") && row["end"].is_number())
            word.t1_ms = seconds_to_ms(row["end"].get<double>());
        if (word.t0_ms < 0 || word.t1_ms < word.t0_ms)
            continue;
        out.words.push_back(std::move(word));
    }
    return out;
}

std::vector<SpeakerTurn> elevenlabs_speaker_turns(const DiarizedTranscript& transcript)
{
    std::vector<SpeakerTurn> turns;
    for (const auto& word : transcript.words) {
        if (word.event || word.text.empty())
            continue;
        if (!turns.empty() && turns.back().speaker == word.speaker) {
            turns.back().text.push_back(' ');
            turns.back().text += word.text;
            turns.back().t1_ms = word.t1_ms;
            continue;
        }
        SpeakerTurn turn;
        turn.speaker = word.speaker;
        turn.text = word.text;
        turn.t0_ms = word.t0_ms;
        turn.t1_ms = word.t1_ms > word.t0_ms ? word.t1_ms : word.t0_ms + 1;
        turns.push_back(std::move(turn));
    }
    return turns;
}

std::string elevenlabs_speaker_text(const DiarizedTranscript& transcript)
{
    const auto turns = elevenlabs_speaker_turns(transcript);
    if (turns.empty())
        return transcript.text;
    std::string out;
    for (const auto& turn : turns) {
        if (!out.empty())
            out += "\n\n";
        if (!turn.speaker.empty()) {
            out += turn.speaker;
            out += ": ";
        }
        out += turn.text;
    }
    return out;
}

DiarizedTranscript elevenlabs_batch_transcribe(
    const std::string& audio_path,
    const ElevenBatchRequest& request)
{
    if (request.url.empty())
        throw std::runtime_error("scribe: url is empty");
    if (request.api_key.empty())
        throw std::runtime_error("scribe: api key is empty");
    if (request.model_id.empty())
        throw std::runtime_error("scribe: model is empty");
    std::ifstream probe(audio_path, std::ios::binary);
    if (!probe)
        throw std::runtime_error("scribe: cannot read " + audio_path);
    probe.close();

    curl_once();
    CURL* curl = curl_easy_init();
    if (!curl)
        throw std::runtime_error("scribe: curl_easy_init failed");

    std::string filename;
    const std::string mime = mime_for(audio_path, filename);
    const std::string auth = request.auth == ElevenBatchAuth::Bearer
        ? "Authorization: Bearer " + request.api_key
        : "xi-api-key: " + request.api_key;
    curl_slist* headers = curl_slist_append(nullptr, auth.c_str());
    curl_mime* form = curl_mime_init(curl);
    curl_mimepart* part = curl_mime_addpart(form);
    curl_mime_name(part, "file");
    curl_mime_filedata(part, audio_path.c_str());
    curl_mime_filename(part, filename.c_str());
    curl_mime_type(part, mime.c_str());
    part = curl_mime_addpart(form);
    curl_mime_name(part, "model_id");
    curl_mime_data(part, request.model_id.c_str(), CURL_ZERO_TERMINATED);
    if (request.diarize) {
        part = curl_mime_addpart(form);
        curl_mime_name(part, "diarize");
        curl_mime_data(part, "true", CURL_ZERO_TERMINATED);
    }

    std::string response;
    curl_easy_setopt(curl, CURLOPT_URL, request.url.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_MIMEPOST, form);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 15L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 180L);

    const CURLcode rc = curl_easy_perform(curl);
    long code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
    curl_mime_free(form);
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    if (rc != CURLE_OK)
        throw std::runtime_error(std::string("scribe: ") + curl_easy_strerror(rc));
    if (code < 200 || code > 299) {
        const std::string snippet = response.size() > 240 ? response.substr(0, 240) : response;
        throw std::runtime_error("scribe HTTP " + std::to_string(code) + ": " + snippet);
    }
    return elevenlabs_parse_transcript(response);
}

} // namespace pm::stt

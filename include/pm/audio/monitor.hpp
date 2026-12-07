#pragma once

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace pm::audio::monitor {

// RMS of one PCM16 window, in dBFS relative to full scale. Not sound pressure.
// Interleaved samples. One channel uses every sample. Two channels use the louder one.
// Silence and an empty window return -120.
double window_rms_dbfs(const int16_t* samples, std::size_t count, int channels) noexcept;

// Preferences for a sound-triggered station. Recording and an alarm are independent.
// Both default off. The station does not open a device or a file; a host pushes PCM
// and, when record is set, writes the clip on the device that is listening.
struct Config {
    int sample_rate = 16000;
    int channels = 1;
    int start_dbfs = -35;
    int release_offset_db = 10;
    int attack_ms = 300;
    int pre_roll_ms = 5000;
    int post_roll_ms = 5000;
    int max_clip_ms = 600000;
    int window_ms = 20;
    bool record = false;
    bool alarm = false;
};

Config clamp(Config in) noexcept;

enum class Phase { Waiting, Recording };

enum class EventKind {
    Level,
    Alarm,
    ClipOpen,
    ClipPcm,
    ClipClose,
    Discard,
};

struct Event {
    EventKind kind = EventKind::Level;
    Phase phase = Phase::Waiting;
    double level_dbfs = -120.0;
    // Frames already seen when this window ended. Not the first frame of the saved audio.
    int64_t at_frame = 0;
    int duration_ms = 0;
    int trigger_offset_ms = 0;
    int ring_ms = 0;
    bool continuation = false;
    bool record = false;
    bool alarm = false;
    std::vector<int16_t> pcm;
};

// Waiting until a loud stretch holds for the attack, then recording until the
// release holds for the post-roll or the clip reaches its maximum.
// A block is copied. It is never read from a capture device here.
class Station {
public:
    explicit Station(Config config);

    const Config& config() const noexcept { return cfg_; }
    // Next window uses this start level. The ring and the open clip stay as they are.
    void set_start_dbfs(int db) noexcept;
    // Next window uses this maximum. An open clip closes when it reaches the new length.
    void set_max_clip_ms(int ms) noexcept;
    // Turns clip writing on or off. Enabling allocates the pre-roll ring if this station started without one.
    void set_record(bool on) noexcept;
    Phase phase() const noexcept { return phase_; }
    // RMS of the latest window. Not a peak, and not sound pressure.
    double level_dbfs() const noexcept { return level_dbfs_; }
    // How much pre-roll is actually stored. Less than the configured pre-roll while the ring is filling.
    int ring_ms() const noexcept;

    std::vector<Event> push(const int16_t* samples, std::size_t count);
    // Closes an open clip. A loud stretch that has not reached the attack is discarded.
    std::vector<Event> disarm();

private:
    Config cfg_;
    std::vector<int16_t> ring_;
    std::size_t ring_pos_ = 0;
    std::size_t ring_count_ = 0;
    std::vector<int16_t> pending_;
    Phase phase_ = Phase::Waiting;
    int64_t at_ = 0;
    int64_t attack_ = 0;
    // Frame where the current attack began. The pre-roll is everything before this.
    int64_t attack_origin_ = 0;
    // The current dip, and every dip since attack_origin_. A dip of 80 ms, or
    // more than 150 ms of dips in total, throws the attack away.
    int64_t attack_gap_ = 0;
    int64_t attack_gap_total_ = 0;
    int64_t quiet_ = 0;
    int64_t clip_ = 0;
    int64_t since_log_ = 0;
    double level_dbfs_ = -120.0;
    bool alarm_sent_ = false;

    std::size_t window_samples() const noexcept;
    int64_t ms_to_frames(int ms) const noexcept;
    int frames_to_ms(int64_t frames) const noexcept;
    void push_ring(const int16_t* samples, std::size_t count);
    std::vector<int16_t> take_ring();
    void clear_ring() noexcept;
    void reset_attack() noexcept;
    void log_line(const char* what, double db, int duration_ms, int pcm_samples, int trigger_ms, bool continuation) const;
    void open_from_ring(std::vector<Event>& out);
    void open_from_window(const int16_t* samples, std::size_t count, std::vector<Event>& out, bool continuation);
    void append_pcm(const int16_t* samples, std::size_t count, double level_dbfs, std::vector<Event>& out);
    void rotate_clip(const int16_t* samples, std::size_t count, int64_t frames, bool below_release, std::vector<Event>& out);
    void close_clip(std::vector<Event>& out);
    void handle_window(const int16_t* samples, std::size_t count, std::vector<Event>& out);
};

struct WavVerdict {
    bool ok = false;
    std::string reason;
    uint32_t data_bytes = 0;
    uint32_t sample_rate = 0;
    uint16_t channels = 0;
    uint16_t bits = 0;
};

// PCM16 RIFF only. A data chunk whose size is past the bytes on hand is rejected.
WavVerdict wav_pcm16(const uint8_t* bytes, std::size_t size);
// Same check against a file. The PCM payload is not loaded.
WavVerdict wav_pcm16_file(const std::filesystem::path& path);

// One file the sink finished. partial means a write failed and the bytes on disk were kept.
struct ClosedClip {
    std::string path;
    int64_t start_frame = 0;
    int64_t trigger_frame = 0;
    int64_t end_frame = 0;
    double level_dbfs = -120.0;
    int duration_ms = 0;
    int trigger_offset_ms = 0;
    bool continuation = false;
    bool partial = false;
};

// What one push or disarm did. closed is empty until the header rewrite checks out.
struct Pump {
    std::string phase;
    double level_dbfs = -120.0;
    bool alarm = false;
    // A new sound, not a later file of the same sound.
    bool started = false;
    int samples = 0;
    std::vector<ClosedClip> closed;
    std::string fault;
};

// Turns station events into WAV files when record is on. Alarm stays a flag for the host.
// The directory is wherever the listening device keeps a take. No microphone is opened.
class ClipSink {
public:
    ClipSink(Config config, std::filesystem::path directory);

    Pump push(const int16_t* samples, std::size_t count);
    Pump disarm();
    void set_start_dbfs(int db) noexcept;
    void set_max_clip_ms(int ms) noexcept;
    void set_record(bool on) noexcept;

private:
    Station station_;
    std::filesystem::path directory_;
    std::filesystem::path path_;
    std::ofstream file_;
    uint32_t data_bytes_ = 0;
    int64_t open_start_frame_ = 0;
    int64_t open_trigger_frame_ = 0;
    int open_offset_ms_ = 0;
    double open_level_ = -120.0;
    bool open_continuation_ = false;
    bool open_ = false;
    bool failed_ = false;
    // Set when a file cannot be created or written. Cleared when a later file opens.
    std::string write_fault_;

    Pump apply(const std::vector<Event>& events, int samples);
    void begin_file(const Event& event);
    void append_file(const int16_t* samples, std::size_t count);
    void finish_file(Pump& pump);
    void drop_file();
};

struct ClipNote {
    std::string id;
    std::string kind;
    bool pinned = false;
    int64_t started_ms = 0;
    uint64_t bytes = 0;
};

struct RetentionQuery {
    int64_t now_ms = 0;
    int retention_days = 7;
    uint64_t budget_bytes = 512ull * 1024ull * 1024ull;
};

// Ids a later pass may delete. Expired unpinned sound_event notes, then the oldest
// unpinned sound_event notes until the rest fit the budget. Ordinary notes and
// pinned notes are never listed. This function does not delete anything.
std::vector<std::string> retention_candidates(const std::vector<ClipNote>& notes, RetentionQuery query);

struct SelfTestReport {
    bool ok = false;
    std::string detail;
};

SelfTestReport run_selftest();

} // namespace pm::audio::monitor

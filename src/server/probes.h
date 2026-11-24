#pragma once
// Probes: named analyses (one app::Session each) run side by side, headless. A pump
// drains their alarms, errors, bitrate samples and clips into sequence-numbered
// buffers that the API serves ("since" queries) and pushes to WebSocket clients.

#include "app/session.h"
#include "server/json.h"
#include "video/audio_decoder.h"
#include "video/audio_meter.h"
#include "video/jpeg_encoder.h"
#include "video/video_decoder.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace vid::server {

struct ProbeConfig {
    std::string name;
    std::string source;     // file path (UTF-8), or a udp:// rtp:// srt:// URL
    bool realtime = false;  // files: paced at the PCR rate (network inputs always are)
    core::Priority3Mode priority3 = core::Priority3Mode::Auto;
    bool capture = false;   // TS clips around Priority 1/2 alarms
    std::string captureDir; // default: <captures>/<probe name>
    bool content = true;    // content checks (C.1-C.5) on real-time inputs: decodes every stream
    double loudnessTarget = -23.0; // C.4, LUFS
    bool autostart = true;  // start when added
};

Json toJson(const ProbeConfig& c);
// A source as typed or pasted: surrounding whitespace and one pair of quotes removed
// (Windows "Copy as path" adds quotes).
std::string cleanSource(std::string_view s);
// cleanSource, and an address:port without a scheme ("239.1.1.1:1234", "@:1234") made
// a udp:// URL: typed bare, it was taken for a file name.
std::string normalizeSource(std::string_view s);
// The source as shown to clients and in logs: an SRT passphrase masked ("*****").
std::string displaySource(const std::string& source);
// From an API request body: "source" is required; the rest default as above.
std::optional<ProbeConfig> probeConfigFromJson(const Json& j, std::string* error);
// Applies the settings in `changes` that may change between runs (not the source).
bool applyProbeChanges(ProbeConfig& c, const Json& changes, std::string* error);

// The event kinds a probe buffers.
enum class EventKind { Alarms, Errors, Bitrates, Clips, Cues };
std::optional<EventKind> eventKindFromName(std::string_view name); // "alarms", "errors", ...

class ProbeManager {
public:
    // Buffer sizes per probe (oldest dropped).
    static constexpr std::size_t kMaxAlarms = 2000;
    static constexpr std::size_t kMaxErrors = 20000;
    static constexpr std::size_t kMaxBitrates = 3600; // an hour of 1 s samples
    static constexpr std::size_t kMaxClips = 200;
    static constexpr std::size_t kMaxCues = 1000; // SCTE 35 messages (splice_null heartbeats aren't kept)

    // What one pump produced, for push to WebSocket clients.
    struct PumpResult {
        std::uint64_t tick = 0; // pumps so far
        std::map<std::string, Json> events; // probe id -> {"run", "alarms", "errors", "bitrates", "clips"} (non-empty)
    };
    using PumpListener = std::function<void(const PumpResult&)>;

    ProbeManager();
    ~ProbeManager();
    ProbeManager(const ProbeManager&) = delete;
    ProbeManager& operator=(const ProbeManager&) = delete;

    // Adds a probe (and starts it if autostart). Returns its id, or nullopt (bad
    // config). A start failure isn't one: the probe stays, with the error in its summary.
    std::optional<std::string> add(ProbeConfig config, std::string* error = nullptr);
    bool remove(const std::string& id);
    // (Re)starts with fresh counters; false if there's no such probe, `changes` are
    // invalid, or it failed to start. `changes` (optional): settings for this and later
    // runs: "realtime", "priority3", "capture", "captureDir", "content", "loudnessTarget",
    // "name" (not the source).
    bool start(const std::string& id, std::string* error = nullptr, const Json* changes = nullptr);
    bool stop(const std::string& id);

    Json list() const;                                   // summaries, in id order
    std::optional<Json> summary(const std::string& id) const;
    std::optional<Json> snapshot(const std::string& id) const;
    // Buffered events with seq > since, at most `limit`: {"run", "events": [...], "next"}.
    // Kinds: alarms, errors, bitrates, clips, cues (SCTE 35).
    std::optional<Json> events(const std::string& id, EventKind kind, std::uint64_t since, std::size_t limit) const;
    std::vector<std::string> ids() const;
    // A plain-text report of the probe as it is now (server/report.h), and a file name for it.
    std::optional<std::string> report(const std::string& id, std::string_view kind, std::string* fileName = nullptr) const;

    // ---- Video: a probe's pictures as JPEG, decoded only while someone watches ----
    struct VideoOptions {
        std::optional<core::Pid> pid; // nullopt: the first video stream
        int maxWidth = 960;           // scaled down to this (0 = full size)
        int quality = 5;              // JPEG qscale 1-31, lower is better
        int fps = 10;                 // at most this many pictures a second
    };
    // A viewer: while it exists the probe decodes and encodes. Not thread-safe.
    class VideoWatch {
    public:
        ~VideoWatch();
        VideoWatch(const VideoWatch&) = delete;
        VideoWatch& operator=(const VideoWatch&) = delete;
        // Waits up to `timeout` for a picture newer than the last one returned; false
        // if none came (or the probe is going away: see closed()).
        bool next(std::vector<std::uint8_t>& jpeg, std::chrono::milliseconds timeout);
        bool closed() const;

    private:
        friend class ProbeManager;
        struct Video;
        explicit VideoWatch(std::shared_ptr<Video> v) : v_(std::move(v)) {}
        std::shared_ptr<Video> v_;
        std::uint64_t seq_ = 0;
    };
    // nullptr if there's no such probe. Another PID than the one decoding restarts the decoder.
    std::unique_ptr<VideoWatch> watchVideo(const std::string& id, const VideoOptions& options);
    // The newest picture as JPEG, if there is one (only while or after someone watched).
    std::optional<std::vector<std::uint8_t>> latestPicture(const std::string& id) const;

    // ---- Audio meters: every decodable audio PID, decoded only while someone watches ----
    class AudioWatch {
    public:
        ~AudioWatch();
        AudioWatch(const AudioWatch&) = delete;
        AudioWatch& operator=(const AudioWatch&) = delete;

    private:
        friend class ProbeManager;
        struct Audio;
        explicit AudioWatch(std::shared_ptr<Audio> a) : a_(std::move(a)) {}
        std::shared_ptr<Audio> a_;
    };
    // While the returned watch exists, the probe's snapshot carries "audio" levels.
    // nullptr if there's no such probe.
    std::unique_ptr<AudioWatch> watchAudio(const std::string& id);

    // Drains every probe's session once. The pump thread calls it; tests may too.
    PumpResult pump();
    void setPumpListener(PumpListener listener);
    void startPump(std::chrono::milliseconds interval = std::chrono::milliseconds(100));
    void stopPump();

private:
    struct Buffer {
        std::uint64_t nextSeq = 1;
        std::deque<std::pair<std::uint64_t, Json>> items;
        void push(Json j, std::size_t max);
        void clear();
    };
    struct Probe {
        std::string id;
        ProbeConfig config;
        // Before the session: they outlive the session's worker, which feeds them packets.
        std::shared_ptr<VideoWatch::Video> video;
        std::shared_ptr<AudioWatch::Audio> audio;
        app::Session session;
        mutable std::mutex mutex; // guards the fields below
        std::string startError;
        std::uint64_t run = 0;    // starts so far: clients reset their views when it changes
        std::int64_t startedAt = 0; // wall clock of the latest start, ms since 1970
        Buffer alarms, errors, bitrates, clips, cues;
        ~Probe(); // closes the video before the session goes
        Buffer& buffer(EventKind k);
        const Buffer& buffer(EventKind k) const;
    };

    std::shared_ptr<Probe> find(const std::string& id) const;
    bool startProbe(Probe& p, std::string* error);
    static Json summaryOf(const Probe& p);
    static Json videoJson(const VideoWatch::Video& v, const app::Snapshot& snap);
    static Json audioJson(const AudioWatch::Audio& a, const app::Snapshot& snap);

    mutable std::mutex mutex_; // guards probes_, nextId_, listener_
    std::map<std::uint64_t, std::shared_ptr<Probe>> probes_; // by id (ids are decimal numbers in the API)
    std::uint64_t nextId_ = 1;
    PumpListener listener_;
    std::uint64_t tick_ = 0;

    std::thread pumpThread_;
    std::mutex pumpMutex_;
    std::condition_variable pumpCv_;
    bool pumpStop_ = false;
};

// Where capture clips go by default: %LOCALAPPDATA%\The_Vidalizer\captures.
std::filesystem::path defaultCaptureRoot();

} // namespace vid::server

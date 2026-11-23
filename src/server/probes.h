#pragma once
// Probes: named analyses (one app::Session each) run side by side, headless. A pump
// drains their alarms, errors, bitrate samples and clips into sequence-numbered
// buffers that the API serves ("since" queries) and pushes to WebSocket clients.

#include "app/session.h"
#include "server/json.h"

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
    bool autostart = true;  // start when added
};

Json toJson(const ProbeConfig& c);
// A source as typed or pasted: surrounding whitespace and one pair of quotes removed
// (Windows "Copy as path" adds quotes).
std::string cleanSource(std::string_view s);
// From an API request body: "source" is required; the rest default as above.
std::optional<ProbeConfig> probeConfigFromJson(const Json& j, std::string* error);

// The event kinds a probe buffers.
enum class EventKind { Alarms, Errors, Bitrates, Clips };
std::optional<EventKind> eventKindFromName(std::string_view name); // "alarms", "errors", ...

class ProbeManager {
public:
    // Buffer sizes per probe (oldest dropped).
    static constexpr std::size_t kMaxAlarms = 2000;
    static constexpr std::size_t kMaxErrors = 20000;
    static constexpr std::size_t kMaxBitrates = 3600; // an hour of 1 s samples
    static constexpr std::size_t kMaxClips = 200;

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
    // (Re)starts with fresh counters; false if there's no such probe or it failed to start.
    bool start(const std::string& id, std::string* error = nullptr);
    bool stop(const std::string& id);

    Json list() const;                                   // summaries, in id order
    std::optional<Json> summary(const std::string& id) const;
    std::optional<Json> snapshot(const std::string& id) const;
    // Buffered events with seq > since, at most `limit`: {"run", "events": [...], "next"}.
    std::optional<Json> events(const std::string& id, EventKind kind, std::uint64_t since, std::size_t limit) const;
    std::vector<std::string> ids() const;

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
        app::Session session;
        mutable std::mutex mutex; // guards the fields below
        std::string startError;
        std::uint64_t run = 0;    // starts so far: clients reset their views when it changes
        Buffer alarms, errors, bitrates, clips;
        Buffer& buffer(EventKind k);
        const Buffer& buffer(EventKind k) const;
    };

    std::shared_ptr<Probe> find(const std::string& id) const;
    bool startProbe(Probe& p, std::string* error);
    static Json summaryOf(const Probe& p);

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

#include "server/probes.h"

#include "app/logging.h"
#include "server/report.h"
#include "core/log.h"
#include "core/srt_input.h"
#include "core/udp_input.h"

#include <algorithm>
#include <charconv>

namespace vid::server {

namespace {

std::optional<std::uint64_t> parseId(std::string_view id)
{
    std::uint64_t v = 0;
    const auto [end, ec] = std::from_chars(id.data(), id.data() + id.size(), v);
    if (ec != std::errc() || end != id.data() + id.size()) return std::nullopt;
    return v;
}

std::optional<core::Priority3Mode> priority3FromName(std::string_view s)
{
    if (s == "auto") return core::Priority3Mode::Auto;
    if (s == "on") return core::Priority3Mode::On;
    if (s == "off") return core::Priority3Mode::Off;
    return std::nullopt;
}

bool isUrl(std::string_view s, std::string_view scheme) { return s.starts_with(scheme); }

} // namespace

std::string cleanSource(std::string_view s)
{
    auto blank = [](char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; };
    while (!s.empty() && blank(s.front())) s.remove_prefix(1);
    while (!s.empty() && blank(s.back())) s.remove_suffix(1);
    if (s.size() >= 2 && (s.front() == '"' || s.front() == '\'') && s.back() == s.front()) {
        s.remove_prefix(1);
        s.remove_suffix(1);
    }
    return std::string(s);
}

std::string normalizeSource(std::string_view text)
{
    std::string s = cleanSource(text);
    // "239.1.1.1:1234", "@:1234", "host:1234?iface=..." with no scheme: a UDP stream.
    // (A Windows path has a colon only after its drive letter, never before digits.)
    if (s.find("://") != std::string::npos) return s;
    const std::string_view v = s;
    const auto query = v.find('?');
    const std::string_view main = v.substr(0, query);
    const auto colon = main.rfind(':');
    if (colon == std::string_view::npos) return s;
    std::string_view host = main.substr(0, colon);
    const std::string_view port = main.substr(colon + 1);
    if (host.starts_with('@')) host.remove_prefix(1);
    const bool portOk = !port.empty() && port.size() <= 5 &&
                        std::all_of(port.begin(), port.end(), [](char c) { return c >= '0' && c <= '9'; });
    const bool hostOk = std::all_of(host.begin(), host.end(), [](char c) {
        return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '.' || c == '-';
    });
    if (portOk && hostOk && host.size() != 1) return "udp://" + s; // not "C:1234"-like
    return s;
}

std::string displaySource(const std::string& source)
{
    if (!isUrl(source, "srt://")) return source;
    const auto ep = core::parseSrtUrl(source);
    return ep ? core::toUrl(*ep, false) : std::string("srt://(unreadable)");
}

std::filesystem::path defaultCaptureRoot() { return logging::defaultLogDir().parent_path() / "captures"; }

Json toJson(const ProbeConfig& c)
{
    return {{"name", c.name},
            {"source", displaySource(c.source)}, // never the SRT passphrase
            {"realtime", c.realtime},
            {"priority3", core::priority3ModeName(c.priority3)},
            {"capture", c.capture},
            {"captureDir", c.captureDir},
            {"content", c.content},
            {"loudnessTarget", c.loudnessTarget},
            {"autostart", c.autostart}};
}

std::optional<ProbeConfig> probeConfigFromJson(const Json& j, std::string* error)
{
    auto fail = [&](std::string why) -> std::optional<ProbeConfig> {
        if (error) *error = std::move(why);
        return std::nullopt;
    };
    if (!j.is_object()) return fail("expected a JSON object");
    ProbeConfig c;
    try {
        if (!j.contains("source") || !j["source"].is_string() || j["source"].get<std::string>().empty())
            return fail("\"source\" (a file path or a udp://, rtp:// or srt:// URL) is required");
        c.source = j["source"].get<std::string>();
        c.name = j.value("name", std::string());
        c.realtime = j.value("realtime", false);
        c.capture = j.value("capture", false);
        c.captureDir = j.value("captureDir", std::string());
        c.content = j.value("content", true);
        c.loudnessTarget = j.value("loudnessTarget", -23.0);
        c.autostart = j.value("autostart", true);
        if (j.contains("priority3")) {
            const auto p3 = priority3FromName(j["priority3"].get<std::string>());
            if (!p3) return fail("\"priority3\" must be \"auto\", \"on\" or \"off\"");
            c.priority3 = *p3;
        }
    } catch (const Json::exception& e) {
        return fail(std::string("bad field type: ") + e.what());
    }
    c.source = normalizeSource(c.source);
    c.captureDir = cleanSource(c.captureDir);
    if (c.source.empty()) return fail("\"source\" is empty");
    // Check URLs now, so a typo is a 400 rather than a probe that never starts.
    std::string why;
    if (isUrl(c.source, "udp://") || isUrl(c.source, "rtp://")) {
        if (!core::parseUdpUrl(c.source, &why)) return fail(why);
    } else if (isUrl(c.source, "srt://")) {
        if (!core::parseSrtUrl(c.source, &why)) return fail(why);
    }
    return c;
}

bool applyProbeChanges(ProbeConfig& c, const Json& j, std::string* error)
{
    auto fail = [&](std::string why) {
        if (error) *error = std::move(why);
        return false;
    };
    if (!j.is_object()) return fail("expected a JSON object");
    if (j.contains("source")) return fail("a probe's source can't change: add a new probe");
    ProbeConfig next = c;
    try {
        if (j.contains("realtime")) next.realtime = j["realtime"].get<bool>();
        if (j.contains("capture")) next.capture = j["capture"].get<bool>();
        if (j.contains("captureDir")) next.captureDir = cleanSource(j["captureDir"].get<std::string>());
        if (j.contains("content")) next.content = j["content"].get<bool>();
        if (j.contains("loudnessTarget")) next.loudnessTarget = j["loudnessTarget"].get<double>();
        if (j.contains("name") && !j["name"].get<std::string>().empty()) next.name = j["name"].get<std::string>();
        if (j.contains("priority3")) {
            const auto p3 = priority3FromName(j["priority3"].get<std::string>());
            if (!p3) return fail("\"priority3\" must be \"auto\", \"on\" or \"off\"");
            next.priority3 = *p3;
        }
    } catch (const Json::exception& e) {
        return fail(std::string("bad field type: ") + e.what());
    }
    c = std::move(next);
    return true;
}

std::optional<EventKind> eventKindFromName(std::string_view name)
{
    if (name == "alarms") return EventKind::Alarms;
    if (name == "errors") return EventKind::Errors;
    if (name == "bitrates") return EventKind::Bitrates;
    if (name == "clips") return EventKind::Clips;
    if (name == "cues") return EventKind::Cues;
    return std::nullopt;
}

// ---------------------------------------------------------------------------
// Video: the session's packet tap feeds a decoder while someone watches; a thread
// encodes the newest picture as JPEG at up to `fps` a second for the viewers.

struct ProbeManager::VideoWatch::Video {
    video::VideoDecoder decoder;
    const app::Session* session = nullptr;
    std::atomic<int> viewers{0};
    std::atomic<int> wantedPid{-1}; // -1: the first video stream
    std::atomic<bool> drained{false}; // endOfStream() sent for the finished file
    // The session's content checks decode every video stream: show their pictures
    // instead of decoding again.
    std::atomic<bool> fromContent{false};
    std::atomic<int> contentPid{-1};          // the PID shown from them
    std::atomic<std::uint64_t> contentNumber{0}; // the last picture taken from them

    std::mutex mutex; // guards the fields below
    std::condition_variable cv; // new picture, stop, close
    std::vector<std::uint8_t> jpeg;
    std::uint64_t seq = 0; // pictures encoded
    bool closing = false;
    VideoOptions options;
    std::uint64_t generation = 0; // the encoder thread runs while this is unchanged
    std::thread thread;

    // Session worker thread, every packet.
    void tap(std::span<const std::uint8_t> packet, core::Pid pid, std::uint8_t streamType)
    {
        if (viewers.load(std::memory_order_relaxed) == 0 || fromContent.load(std::memory_order_relaxed)) return;
        if (!decoder.pid()) {
            const int want = wantedPid.load();
            const bool match = want < 0 ? video::codecForStreamType(streamType) != video::Codec::None
                                        : pid == static_cast<core::Pid>(want);
            if (!match || !decoder.start(pid, streamType)) return;
            if (viewers.load() == 0) { // the last viewer left meanwhile
                decoder.stop();
                return;
            }
            drained = false;
            core::coreLog()->debug("Video: decoding PID {:#06x} for the web UI", pid);
        }
        decoder.pushPacket(packet, pid);
    }

    bool addViewer(const VideoOptions& o)
    {
        std::lock_guard lock(mutex);
        if (closing) return false;
        ++viewers;
        options = o;
        options.fps = std::clamp(o.fps, 1, 30);
        const int want = o.pid ? static_cast<int>(*o.pid) : -1;
        if (wantedPid.exchange(want) != want) { // the tap restarts the decoder on the wanted PID
            decoder.stop();
            contentNumber = 0; // picture numbers are per PID
        }
        if (!thread.joinable()) {
            const std::uint64_t gen = ++generation;
            thread = std::thread([this, gen] { encodeLoop(gen); });
        }
        return true;
    }

    void removeViewer()
    {
        std::thread t;
        {
            std::lock_guard lock(mutex);
            if (--viewers > 0) return;
            ++generation;
            t = std::move(thread);
        }
        cv.notify_all();
        if (t.joinable()) t.join();
        decoder.stop(); // nobody watching: no decoding
    }

    void encodeLoop(std::uint64_t gen)
    {
        video::JpegEncoder encoder;
        video::Picture picture;
        std::vector<std::uint8_t> buffer;
        for (;;) {
            VideoOptions o;
            {
                std::unique_lock lock(mutex);
                const auto interval = std::chrono::milliseconds(1000 / std::max(1, options.fps));
                cv.wait_for(lock, interval, [&] { return generation != gen || closing; });
                if (generation != gen || closing) return;
                o = options;
            }
            // A file read to its end: the decoder still holds a few pictures.
            if (session && session->state() == app::SessionState::Finished && decoder.pid() && !drained.exchange(true))
                decoder.endOfStream();
            if (fromContent) {
                const int want = wantedPid.load();
                const auto pid = want < 0 ? std::nullopt : std::optional<core::Pid>(static_cast<core::Pid>(want));
                core::Pid shown = 0;
                if (!session || !session->contentPicture(pid, picture, contentNumber.load(), &shown)) continue;
                contentPid = shown;
                contentNumber = picture.number;
            } else if (!decoder.takePicture(picture)) {
                continue;
            }
            if (!encoder.encode(picture, o.maxWidth, o.quality, buffer)) continue;
            {
                std::lock_guard lock(mutex);
                jpeg.swap(buffer);
                ++seq;
            }
            cv.notify_all();
        }
    }

    // A new run: start over (the tap picks the PID again).
    void reset()
    {
        decoder.stop();
        drained = false;
        contentNumber = 0;
        contentPid = -1;
        std::lock_guard lock(mutex);
        jpeg.clear();
    }

    // The probe is going: stop for good; viewers see closed().
    void close()
    {
        std::thread t;
        {
            std::lock_guard lock(mutex);
            closing = true;
            ++generation;
            t = std::move(thread);
            session = nullptr;
        }
        cv.notify_all();
        if (t.joinable()) t.join();
        decoder.stop();
    }
};

ProbeManager::VideoWatch::~VideoWatch() { v_->removeViewer(); }

bool ProbeManager::VideoWatch::next(std::vector<std::uint8_t>& jpeg, std::chrono::milliseconds timeout)
{
    std::unique_lock lock(v_->mutex);
    v_->cv.wait_for(lock, timeout, [&] { return (v_->seq > seq_ && !v_->jpeg.empty()) || v_->closing; });
    if (v_->closing || v_->seq <= seq_ || v_->jpeg.empty()) return false;
    jpeg = v_->jpeg;
    seq_ = v_->seq;
    return true;
}

bool ProbeManager::VideoWatch::closed() const
{
    std::lock_guard lock(v_->mutex);
    return v_->closing;
}

std::unique_ptr<ProbeManager::VideoWatch> ProbeManager::watchVideo(const std::string& id, const VideoOptions& options)
{
    const auto p = find(id);
    if (!p || !p->video->addViewer(options)) return nullptr;
    return std::unique_ptr<VideoWatch>(new VideoWatch(p->video));
}

std::optional<std::vector<std::uint8_t>> ProbeManager::latestPicture(const std::string& id) const
{
    const auto p = find(id);
    if (!p) return std::nullopt;
    std::lock_guard lock(p->video->mutex);
    if (p->video->jpeg.empty()) return std::nullopt;
    return p->video->jpeg;
}

Json ProbeManager::videoJson(const VideoWatch::Video& v, const app::Snapshot& snap)
{
    // pid() is current at once; the stats are updated by the decoder thread, later.
    std::optional<core::Pid> active = v.decoder.pid();
    video::DecoderStats s = v.decoder.stats();
    if (v.fromContent && snap.content) { // shown from the content checks' decoders
        const int shown = v.contentPid.load();
        active.reset();
        for (const auto& c : snap.content->video)
            if (static_cast<int>(c.pid) == shown || (shown < 0 && !active && v.wantedPid.load() < 0)) {
                active = c.pid;
                s = c.decoder;
                if (static_cast<int>(c.pid) == shown) break;
            }
        if (v.viewers.load() == 0) active.reset(); // nobody watching: nothing shown
    }
    Json j = {{"viewers", v.viewers.load()},
              {"wantedPid", v.wantedPid.load() < 0 ? Json(nullptr) : Json(v.wantedPid.load())},
              {"pid", active ? Json(*active) : Json(nullptr)}};
    if (active) {
        j["codec"] = video::codecName(s.codec);
        j["profile"] = s.profile;
        j["pixelFormat"] = s.pixelFormat;
        j["width"] = s.width;
        j["height"] = s.height;
        j["displayAspect"] = s.displayAspect;
        j["interlaced"] = s.interlaced;
        j["fps"] = s.framesPerSecond;
        j["frames"] = s.frames;
        j["keyFrames"] = s.keyFrames;
        j["corruptFrames"] = s.corruptFrames;
        j["decodeErrors"] = s.decodeErrors;
        j["lastError"] = s.lastError;
    }
    return j;
}

// ---------------------------------------------------------------------------
// Audio meters: while someone watches, every decodable audio PID in the PMTs gets a
// decoder, fed by the packet tap through a table it reads without locking; a thread
// moves the decoded audio into each PID's meter (10 Hz) and re-reads the PMTs (1 Hz).

struct ProbeManager::AudioWatch::Audio {
    struct Entry {
        Entry(core::Pid p, core::AudioCoding c) : pid(p), coding(c) { decoder.start(p, c); }
        core::Pid pid;
        core::AudioCoding coding;
        video::AudioDecoder decoder;
        mutable std::mutex mutex; // meter
        video::AudioMeter meter;
    };
    using Table = std::vector<std::shared_ptr<Entry>>;

    std::atomic<std::shared_ptr<const Table>> table{std::make_shared<const Table>()};
    const app::Session* session = nullptr; // guarded by mutex
    std::atomic<int> watchers{0};
    std::atomic<bool> fromContent{false}; // the content checks meter every audio PID already
    std::mutex mutex; // the fields below
    std::condition_variable cv;
    bool closing = false;
    std::uint64_t generation = 0;
    std::thread thread;

    // Session worker thread, every packet.
    void tap(std::span<const std::uint8_t> packet, core::Pid pid)
    {
        if (watchers.load(std::memory_order_relaxed) == 0 || fromContent.load(std::memory_order_relaxed)) return;
        const auto t = table.load();
        for (const auto& e : *t)
            if (e->pid == pid) {
                e->decoder.pushPacket(packet, pid);
                return;
            }
    }

    bool addWatcher()
    {
        std::lock_guard lock(mutex);
        if (closing) return false;
        ++watchers;
        if (!thread.joinable()) { // the first watcher (the last one leaving joins it)
            const std::uint64_t gen = ++generation;
            thread = std::thread([this, gen] { loop(gen); });
        }
        return true;
    }

    void removeWatcher()
    {
        std::thread t;
        {
            std::lock_guard lock(mutex);
            if (--watchers > 0) return;
            ++generation;
            t = std::move(thread);
        }
        cv.notify_all();
        if (t.joinable()) t.join();
        table.store(std::make_shared<const Table>()); // decoders stop with their entries
    }

    void loop(std::uint64_t gen)
    {
        for (int tick = 0;; ++tick) {
            {
                std::unique_lock lock(mutex);
                if (tick > 0) cv.wait_for(lock, std::chrono::milliseconds(100), [&] { return generation != gen || closing; });
                if (generation != gen || closing) return;
                // The PMTs once a second; every tick while there's nothing to meter yet
                // (the meters open before the probe starts, or before its PMTs come).
                if (session && (tick % 10 == 0 || table.load()->empty())) refresh(*session);
            }
            std::vector<video::AudioChunk> chunks;
            for (const auto& e : *table.load()) {
                chunks.clear();
                e->decoder.takeChunks(chunks);
                std::lock_guard lock(e->mutex);
                for (const auto& c : chunks) e->meter.feed(c);
            }
        }
    }

    // The decodable audio PIDs of the current PMTs; entries kept for PIDs that stay.
    void refresh(const app::Session& s) // mutex held (session stays valid)
    {
        std::map<core::Pid, core::AudioCoding> wanted;
        for (const auto& [num, prog] : s.snapshot().programs) {
            if (!prog.pmt) continue;
            for (const auto& es : prog.pmt->streams) {
                const core::AudioCoding coding = core::audioCoding(es);
                if (video::AudioDecoder::canDecode(coding)) wanted.emplace(es.pid, coding);
            }
        }
        const auto current = table.load();
        bool same = current->size() == wanted.size();
        for (const auto& e : *current) same = same && wanted.contains(e->pid) && wanted.at(e->pid) == e->coding;
        if (same) return;
        auto next = std::make_shared<Table>();
        for (const auto& [pid, coding] : wanted) {
            const auto it = std::find_if(current->begin(), current->end(), [&](const auto& e) { return e->pid == pid && e->coding == coding; });
            next->push_back(it != current->end() ? *it : std::make_shared<Entry>(pid, coding));
        }
        table.store(std::move(next));
    }

    void reset() { table.store(std::make_shared<const Table>()); } // a new run: decoders start over

    void close()
    {
        std::thread t;
        {
            std::lock_guard lock(mutex);
            closing = true;
            ++generation;
            t = std::move(thread);
            session = nullptr;
        }
        cv.notify_all();
        if (t.joinable()) t.join();
        table.store(std::make_shared<const Table>());
    }
};

ProbeManager::AudioWatch::~AudioWatch() { a_->removeWatcher(); }

std::unique_ptr<ProbeManager::AudioWatch> ProbeManager::watchAudio(const std::string& id)
{
    const auto p = find(id);
    if (!p || !p->audio->addWatcher()) return nullptr;
    return std::unique_ptr<AudioWatch>(new AudioWatch(p->audio));
}

namespace {
Json audioPidJson(core::Pid pid, core::AudioCoding coding, const video::AudioStats& s, const video::AudioMeter::Reading& r)
{
    Json levels = Json::array();
    for (const auto& c : r.channels)
        levels.push_back({{"peak", c.peakDb}, {"rms", c.rmsDb}, {"hold", c.holdDb}, {"silentFor", c.silentFor}});
    auto lufs = [](const std::optional<double>& v) { return v ? Json(*v) : Json(nullptr); };
    return {{"pid", pid},
            {"coding", core::audioCodingName(coding)},
            {"sampleRate", s.sampleRate},
            {"channels", s.channels},
            {"layout", s.layout},
            {"profile", s.profile},
            {"bitrate", s.bitrate},
            {"decodeErrors", s.decodeErrors},
            {"clipped", r.clipped},
            {"seconds", r.seconds},
            {"levels", std::move(levels)},
            {"loudness",
             {{"momentary", lufs(r.momentary)}, {"shortTerm", lufs(r.shortTerm)}, {"integrated", lufs(r.integrated)}}}};
}
} // namespace

Json ProbeManager::audioJson(const AudioWatch::Audio& a, const app::Snapshot& snap)
{
    Json pids = Json::array();
    if (a.fromContent && snap.content) { // the content checks meter every audio PID
        for (const auto& c : snap.content->audio) pids.push_back(audioPidJson(c.pid, c.coding, c.decoder, c.levels));
        return {{"watchers", a.watchers.load()}, {"pids", std::move(pids)}};
    }
    for (const auto& e : *a.table.load()) {
        const video::AudioStats s = e->decoder.stats();
        video::AudioMeter::Reading r;
        {
            std::lock_guard lock(e->mutex);
            r = e->meter.read();
        }
        pids.push_back(audioPidJson(e->pid, e->coding, s, r));
    }
    return {{"watchers", a.watchers.load()}, {"pids", std::move(pids)}};
}

ProbeManager::Probe::~Probe()
{
    if (video) video->close();
    if (audio) audio->close();
}

// ---------------------------------------------------------------------------

void ProbeManager::Buffer::push(Json j, std::size_t max)
{
    items.emplace_back(nextSeq++, std::move(j));
    while (items.size() > max) items.pop_front();
}

void ProbeManager::Buffer::clear() { items.clear(); } // seq keeps counting: "since" stays valid

ProbeManager::Buffer& ProbeManager::Probe::buffer(EventKind k)
{
    switch (k) {
    case EventKind::Alarms: return alarms;
    case EventKind::Errors: return errors;
    case EventKind::Bitrates: return bitrates;
    case EventKind::Cues: return cues;
    case EventKind::Clips: break;
    }
    return clips;
}

const ProbeManager::Buffer& ProbeManager::Probe::buffer(EventKind k) const
{
    return const_cast<Probe*>(this)->buffer(k);
}

ProbeManager::ProbeManager() = default;

ProbeManager::~ProbeManager()
{
    stopPump();
    std::map<std::uint64_t, std::shared_ptr<Probe>> probes;
    {
        std::lock_guard lock(mutex_);
        probes.swap(probes_);
    }
    for (auto& [id, p] : probes) p->session.stop();
}

std::shared_ptr<ProbeManager::Probe> ProbeManager::find(const std::string& id) const
{
    const auto n = parseId(id);
    if (!n) return nullptr;
    std::lock_guard lock(mutex_);
    const auto it = probes_.find(*n);
    return it == probes_.end() ? nullptr : it->second;
}

std::optional<std::string> ProbeManager::add(ProbeConfig config, std::string* error)
{
    config.source = normalizeSource(config.source);
    if (config.source.empty()) {
        if (error) *error = "no source";
        return std::nullopt;
    }
    auto p = std::make_shared<Probe>();
    p->video = std::make_shared<VideoWatch::Video>();
    p->video->session = &p->session;
    p->audio = std::make_shared<AudioWatch::Audio>();
    p->audio->session = &p->session;
    p->session.setPacketTap([v = p->video.get(), a = p->audio.get()](std::span<const std::uint8_t> packet, core::Pid pid,
                                                                     std::uint8_t streamType, core::Time) {
        v->tap(packet, pid, streamType);
        a->tap(packet, pid);
    });
    {
        std::lock_guard lock(mutex_);
        p->id = std::to_string(nextId_++);
        if (config.name.empty()) config.name = "Probe " + p->id;
        p->config = std::move(config);
        probes_.emplace(std::stoull(p->id), p);
    }
    core::coreLog()->info("Probe {} \"{}\" added: {}", p->id, p->config.name, displaySource(p->config.source));
    if (p->config.autostart) {
        std::string why;
        if (!startProbe(*p, &why)) core::coreLog()->warn("Probe {} didn't start: {}", p->id, why);
    }
    return p->id;
}

bool ProbeManager::remove(const std::string& id)
{
    const auto n = parseId(id);
    std::shared_ptr<Probe> p;
    {
        std::lock_guard lock(mutex_);
        if (!n || !probes_.contains(*n)) return false;
        p = probes_.at(*n);
        probes_.erase(*n);
    }
    p->session.stop();
    core::coreLog()->info("Probe {} \"{}\" removed", p->id, p->config.name);
    return true;
}

bool ProbeManager::start(const std::string& id, std::string* error, const Json* changes)
{
    const auto p = find(id);
    if (!p) {
        if (error) *error = "no such probe";
        return false;
    }
    if (changes) {
        std::lock_guard lock(p->mutex);
        if (!applyProbeChanges(p->config, *changes, error)) return false;
    }
    return startProbe(*p, error);
}

bool ProbeManager::stop(const std::string& id)
{
    const auto p = find(id);
    if (!p) return false;
    p->session.stop();
    return true;
}

bool ProbeManager::startProbe(Probe& p, std::string* error)
{
    const ProbeConfig& c = p.config;
    core::AnalyzerOptions options;
    options.priority3 = c.priority3;
    if (c.content) {
        video::ContentOptions content;
        content.loudnessTarget = c.loudnessTarget;
        p.session.setContentChecks(content);
    } else {
        p.session.setContentChecks(std::nullopt);
    }

    if (c.capture) {
        core::CaptureOptions capture;
        capture.directory = c.captureDir.empty() ? defaultCaptureRoot() / pathFromUtf8(c.name) : pathFromUtf8(c.captureDir);
        p.session.setCapture(capture);
    } else {
        p.session.setCapture(std::nullopt);
    }

    // A new run: the old events go (their seq numbers stay used, so "since" from
    // before the restart returns only the new run's events). Under the probe's lock,
    // which the pump also drains under, so nothing of the old run lands in the new one.
    {
        std::lock_guard lock(p.mutex);
        p.session.stop();
        p.video->reset();
        p.audio->reset();
        ++p.run;
        p.startedAt = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::system_clock::now().time_since_epoch())
                          .count();
        p.startError.clear();
        p.alarms.clear();
        p.errors.clear();
        p.bitrates.clear();
        p.clips.clear();
        p.cues.clear();
        std::vector<core::CueEvent> q;
        p.session.drainCues(q);
        std::vector<core::AlarmEvent> a; // what the stopped run left queued
        std::vector<core::ErrorEvent> e;
        std::vector<app::BitrateSample> b;
        std::vector<core::CaptureClip> k;
        p.session.drainAlarms(a);
        p.session.drainErrors(e);
        p.session.drainBitrateSamples(b);
        p.session.drainClips(k);
    }

    std::string why;
    bool ok = false;
    if (isUrl(c.source, "udp://") || isUrl(c.source, "rtp://")) {
        if (const auto ep = core::parseUdpUrl(c.source, &why)) ok = p.session.startUdp(*ep, options, &why);
    } else if (isUrl(c.source, "srt://")) {
        if (const auto ep = core::parseSrtUrl(c.source, &why)) ok = p.session.startSrt(*ep, options, &why);
    } else {
        core::FileRunOptions run;
        run.realtime = c.realtime;
        ok = p.session.startFile(pathFromUtf8(c.source), run, options, &why);
    }
    const bool content = ok && p.session.contentActive();
    p.video->fromContent = content;
    p.audio->fromContent = content;
    if (!ok) {
        std::lock_guard lock(p.mutex);
        p.startError = why;
        if (error) *error = why;
    } else {
        core::coreLog()->info("Probe {} \"{}\" started (run {})", p.id, c.name, p.run);
    }
    return ok;
}

Json ProbeManager::summaryOf(const Probe& p)
{
    const app::Snapshot s = p.session.snapshot();
    int worst = 0; // highest-priority active alarm: 1 is worst; 0 = none
    for (const auto& a : s.activeAlarms) {
        const int pr = core::info(a.indicator).priority;
        if (worst == 0 || pr < worst) worst = pr;
    }
    Json counts = Json::array({0, 0, 0, 0, 0}); // errors per priority 1, 2, 3, PES, content
    for (std::size_t i = 0; i < core::kIndicatorCount; ++i)
        counts[core::kIndicatorInfo[i].priority - 1] = counts[core::kIndicatorInfo[i].priority - 1].get<std::uint64_t>() + s.indicators[i].count;

    std::lock_guard lock(p.mutex);
    return {{"id", p.id},
            {"config", toJson(p.config)},
            {"run", p.run},
            {"startedAt", p.startedAt},
            {"state", app::stateName(s.state)},
            {"startError", p.startError},
            {"inSync", s.inSync},
            {"bitrate", s.bitrate},
            {"elapsed", seconds(s.elapsed)},
            {"totalPackets", s.totalPackets},
            {"activeAlarms", s.activeAlarms.size()},
            {"worstActivePriority", worst},
            {"errorsByPriority", std::move(counts)},
            {"siStandard", core::siStandardName(s.siStandard)}};
}

Json ProbeManager::list() const
{
    std::vector<std::shared_ptr<Probe>> probes;
    {
        std::lock_guard lock(mutex_);
        for (const auto& [id, p] : probes_) probes.push_back(p);
    }
    Json out = Json::array();
    for (const auto& p : probes) out.push_back(summaryOf(*p));
    return out;
}

std::optional<Json> ProbeManager::summary(const std::string& id) const
{
    const auto p = find(id);
    if (!p) return std::nullopt;
    return summaryOf(*p);
}

std::optional<Json> ProbeManager::snapshot(const std::string& id) const
{
    const auto p = find(id);
    if (!p) return std::nullopt;
    const app::Snapshot s = p->session.snapshot();
    Json j = toJson(s);
    std::lock_guard lock(p->mutex);
    j["id"] = p->id;
    j["run"] = p->run;
    j["video"] = videoJson(*p->video, s);
    j["audio"] = audioJson(*p->audio, s);
    return j;
}

std::optional<Json> ProbeManager::events(const std::string& id, EventKind kind, std::uint64_t since, std::size_t limit) const
{
    const auto p = find(id);
    if (!p) return std::nullopt;
    std::lock_guard lock(p->mutex);
    const Buffer& b = p->buffer(kind);
    Json items = Json::array();
    std::uint64_t next = since;
    // Items are in seq order: skip to the first one after `since`.
    auto it = std::upper_bound(b.items.begin(), b.items.end(), since,
                               [](std::uint64_t s, const auto& item) { return s < item.first; });
    for (; it != b.items.end() && items.size() < limit; ++it) {
        Json j = it->second;
        j["seq"] = it->first;
        items.push_back(std::move(j));
        next = it->first;
    }
    return Json{{"run", p->run}, {"events", std::move(items)}, {"next", next}};
}

std::optional<std::string> ProbeManager::report(const std::string& id, std::string_view kindName, std::string* fileName) const
{
    const auto kind = reportKindFromName(kindName);
    if (!kind) return std::nullopt;
    ReportInput in;
    const auto summary = this->summary(id);
    const auto snap = snapshot(id);
    if (!summary || !snap) return std::nullopt;
    in.summary = *summary;
    in.snapshot = *snap;
    in.indicators = indicatorTable();
    if (*kind == ReportKind::Alarms) {
        in.alarms = events(id, EventKind::Alarms, 0, kMaxAlarms)->at("events");
        in.errors = events(id, EventKind::Errors, 0, kMaxErrors)->at("events");
    }
    if (fileName) *fileName = reportFileName(*kind, in.summary["config"].value("name", std::string()), in.exportedAt);
    return makeReport(*kind, in);
}

std::vector<std::string> ProbeManager::ids() const
{
    std::lock_guard lock(mutex_);
    std::vector<std::string> out;
    for (const auto& [id, p] : probes_) out.push_back(p->id);
    return out;
}

ProbeManager::PumpResult ProbeManager::pump()
{
    std::vector<std::shared_ptr<Probe>> probes;
    PumpResult result;
    {
        std::lock_guard lock(mutex_);
        for (const auto& [id, p] : probes_) probes.push_back(p);
        result.tick = ++tick_;
    }
    for (const auto& p : probes) {
        std::vector<core::AlarmEvent> alarms;
        std::vector<core::ErrorEvent> errors;
        std::vector<app::BitrateSample> samples;
        std::vector<core::CaptureClip> clips;
        std::vector<core::CueEvent> cues;
        std::lock_guard lock(p->mutex);
        // Errors before alarms, as the GUI does: a clear then always follows its errors.
        p->session.drainErrors(errors);
        p->session.drainAlarms(alarms);
        p->session.drainBitrateSamples(samples);
        p->session.drainClips(clips);
        p->session.drainCues(cues);
        std::erase_if(cues, [](const core::CueEvent& c) { return c.info && c.info->commandType == 0x00; }); // heartbeats
        if (alarms.empty() && errors.empty() && samples.empty() && clips.empty() && cues.empty()) continue;

        Json pushed = Json::object();
        auto add = [&](const char* name, Buffer& buffer, std::size_t max, const auto& items) {
            if (items.empty()) return;
            Json arr = Json::array();
            for (const auto& item : items) {
                Json j = toJson(item);
                buffer.push(j, max);
                j["seq"] = buffer.nextSeq - 1;
                arr.push_back(std::move(j));
            }
            pushed[name] = std::move(arr);
        };
        add("errors", p->errors, kMaxErrors, errors);
        add("alarms", p->alarms, kMaxAlarms, alarms);
        add("bitrates", p->bitrates, kMaxBitrates, samples);
        add("clips", p->clips, kMaxClips, clips);
        add("cues", p->cues, kMaxCues, cues);
        pushed["run"] = p->run;
        result.events.emplace(p->id, std::move(pushed));
    }
    PumpListener listener;
    {
        std::lock_guard lock(mutex_);
        listener = listener_;
    }
    if (listener) listener(result);
    return result;
}

void ProbeManager::setPumpListener(PumpListener listener)
{
    std::lock_guard lock(mutex_);
    listener_ = std::move(listener);
}

void ProbeManager::startPump(std::chrono::milliseconds interval)
{
    stopPump();
    pumpStop_ = false;
    pumpThread_ = std::thread([this, interval] {
        std::unique_lock lock(pumpMutex_);
        while (!pumpStop_) {
            lock.unlock();
            pump();
            lock.lock();
            pumpCv_.wait_for(lock, interval, [this] { return pumpStop_; });
        }
    });
}

void ProbeManager::stopPump()
{
    {
        std::lock_guard lock(pumpMutex_);
        pumpStop_ = true;
    }
    pumpCv_.notify_all();
    if (pumpThread_.joinable()) pumpThread_.join();
}

} // namespace vid::server

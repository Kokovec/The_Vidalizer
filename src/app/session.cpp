#include "app/session.h"

#include "core/file_probe.h"

#include <spdlog/spdlog.h>

#include <format>

namespace vid::app {

using namespace std::chrono_literals;

namespace {
constexpr std::size_t kMaxPending = 100000; // if the UI stops draining, drop the oldest
constexpr core::Time kSampleInterval = 1s;

std::string utf8(const std::filesystem::path& p)
{
    const auto s = p.u8string();
    return {reinterpret_cast<const char*>(s.data()), s.size()};
}
} // namespace

const char* stateName(SessionState s)
{
    switch (s) {
    case SessionState::Idle: return "Idle";
    case SessionState::Running: return "Running";
    case SessionState::Finished: return "Finished";
    case SessionState::Stopped: return "Stopped";
    case SessionState::Failed: return "Failed";
    }
    return "?";
}

Session::~Session() { stop(); }

bool Session::startFile(const std::filesystem::path& path, const core::FileRunOptions& options,
                        const core::AnalyzerOptions& analyzerOptions, std::string* error)
{
    stop();

    auto input = std::make_unique<core::FileInput>();
    if (!input->open(path, error)) {
        state_ = SessionState::Failed;
        return false;
    }
    // Time base: PCR, or (files without PCR) a packet rate from the TDT/TOT.
    core::AnalyzerOptions ao = analyzerOptions;
    std::string timeBase = "PCR";
    if (ao.clock == core::ClockSource::Pcr) {
        const auto tb = core::chooseFileTimeBase(path);
        ao.clock = tb.clock;
        ao.packetRate = tb.packetRate;
        timeBase = tb.description;
    } else if (ao.clock == core::ClockSource::PacketRate) {
        timeBase = std::format("given rate: {:.0f} packets/s", ao.packetRate);
    }
    prepare(utf8(path), input->size(), ao, options.realtime);
    {
        std::lock_guard lock(mutex_);
        timeBase_ = timeBase;
    }

    stop_ = false;
    state_ = SessionState::Running;
    spdlog::info("Analysis started: {}{}", source_, options.realtime ? " (real time)" : "");
    worker_ = std::thread(&Session::runFile, this, std::move(input), options);
    return true;
}

bool Session::startUdp(const core::UdpEndpoint& endpoint, core::AnalyzerOptions analyzerOptions, std::string* error)
{
    stop();

    auto input = std::make_unique<core::UdpInput>();
    if (!input->open(endpoint, error)) {
        state_ = SessionState::Failed;
        return false;
    }
    analyzerOptions.clock = core::ClockSource::Arrival; // live input: time is when packets arrive
    prepare(core::toUrl(endpoint), 0, analyzerOptions, true);
    {
        std::lock_guard lock(mutex_);
        timeBase_ = "packet arrival time";
    }
    {
        std::lock_guard lock(mutex_);
        network_ = core::UdpStats{};
        network_->localPort = input->boundPort();
    }

    stop_ = false;
    state_ = SessionState::Running;
    spdlog::info("Analysis started: {}", source_);
    worker_ = std::thread(&Session::runUdp, this, std::move(input));
    return true;
}

bool Session::startSrt(const core::SrtEndpoint& endpoint, core::AnalyzerOptions analyzerOptions, std::string* error)
{
    stop();

    auto input = std::make_unique<core::SrtInput>();
    if (!input->open(endpoint, error)) {
        state_ = SessionState::Failed;
        return false;
    }
    analyzerOptions.clock = core::ClockSource::Arrival;
    prepare(core::toUrl(endpoint), 0, analyzerOptions, true);
    {
        std::lock_guard lock(mutex_);
        timeBase_ = "packet arrival time";
    }
    {
        std::lock_guard lock(mutex_);
        srt_ = core::SrtStats{};
        srt_->mode = endpoint.mode;
        srt_->localPort = input->boundPort();
        srt_->state = endpoint.mode == core::SrtMode::Listener ? core::SrtConnectionState::Listening
                                                               : core::SrtConnectionState::Connecting;
    }

    stop_ = false;
    state_ = SessionState::Running;
    spdlog::info("Analysis started: {}", source_);
    worker_ = std::thread(&Session::runSrt, this, std::move(input));
    return true;
}

void Session::prepare(std::string source, std::uint64_t sourceSize, const core::AnalyzerOptions& analyzerOptions,
                      bool realtime)
{
    // The previous run's decoders stop outside the lock (they join threads).
    std::unique_ptr<video::ContentMonitor> oldContent;
    std::lock_guard lock(mutex_);
    oldContent = std::move(content_);
    if (!contentOptions_)
        contentNote_ = "off";
    else if (!realtime)
        contentNote_ = "the file isn't read in real time";
    else {
        contentNote_.clear();
        content_ = std::make_unique<video::ContentMonitor>(*contentOptions_);
    }
    contentPsiVersion_ = ~0ull;
    analyzer_ = std::make_unique<core::Analyzer>(analyzerOptions);
    capture_.reset();
    if (captureOptions_) {
        capture_ = std::make_unique<core::ErrorCapture>(*captureOptions_);
        capture_->setClipCallback([this](const core::CaptureClip& clip) {
            pendingClips_.push_back(clip); // mutex_ held: called from feed()/advance()/finish()
            if (pendingClips_.size() > 1000) pendingClips_.pop_front();
        });
        capture_->setVideoPidFilter([this](core::Pid pid) { return core::isVideoStreamType(streamTypeOf(pid)); });
    }
    analyzer_->setAlarmCallback([this](const core::AlarmEvent& e) {
        // Runs inside feed()/advance(), so mutex_ is already held by the worker.
        pendingAlarms_.push_back(e);
        if (pendingAlarms_.size() > kMaxPending) pendingAlarms_.pop_front();
        if (capture_) capture_->onAlarm(e);
    });
    analyzer_->setErrorCallback([this](const core::ErrorEvent& e) {
        pendingErrors_.push_back(e); // mutex_ held: called from feed()/advance()
        if (pendingErrors_.size() > kMaxPendingErrors) pendingErrors_.pop_front();
    });
    analyzer_->setCueCallback([this](const core::CueEvent& e) {
        pendingCues_.push_back(e); // mutex_ held: called from feed()
        if (pendingCues_.size() > core::Analyzer::kMaxCues) pendingCues_.pop_front();
    });
    analyzer_->setPacketCallback([this](std::span<const std::uint8_t> packet, core::Pid pid, core::Time t) {
        if (capture_) capture_->onPacket(packet, pid, t);
        if (content_) {
            // Decoders start as soon as the PMTs name the streams: a key frame in the
            // same chunk as the PMT would otherwise go by before them.
            if (contentPsiVersion_ != analyzer_->psiVersion()) {
                content_->setStreams(video::contentStreams(analyzer_->programs()));
                contentPsiVersion_ = analyzer_->psiVersion();
            }
            content_->pushPacket(packet, pid);
        }
        if (tap_) tap_(packet, pid, streamTypeOf(pid), t);
    });
    source_ = std::move(source);
    sourceSize_ = sourceSize;
    bytesRead_ = 0;
    network_.reset();
    srt_.reset();
    pendingAlarms_.clear();
    pendingSamples_.clear();
    pendingClips_.clear();
    pendingCues_.clear();
    pendingErrors_.clear();
    streamTypesVersion_ = ~0ull; // a new analyzer starts its PSI version over
    nextSample_ = kSampleInterval;
}

void Session::stop()
{
    if (!worker_.joinable()) return;
    stop_ = true;
    worker_.join();
}

void Session::runFile(std::unique_ptr<core::FileInput> input, core::FileRunOptions options)
{
    core::runFile(
        *input,
        [this, &input](std::span<const std::uint8_t> chunk, core::Time arrival) {
            std::lock_guard lock(mutex_);
            analyzer_->feed(chunk, arrival);
            bytesRead_ = input->position();
            afterFeed();
            return analyzer_->now();
        },
        options, &stop_);
    if (!stop_.load()) { // read to the end
        std::lock_guard lock(mutex_);
        analyzer_->endOfInput();
        if (content_) content_->endOfStream();
    }
    finishCapture();

    const bool stopped = stop_.load();
    state_ = stopped ? SessionState::Stopped : SessionState::Finished;
    spdlog::info("Analysis {}: {}", stopped ? "stopped" : "finished", source_);
}

void Session::runUdp(std::unique_ptr<core::UdpInput> input)
{
    input->run(
        [this](std::span<const std::uint8_t> ts, core::Time arrival, const core::UdpStats& stats) {
            std::lock_guard lock(mutex_);
            analyzer_->feed(ts, arrival);
            bytesRead_ += ts.size();
            network_ = stats;
            afterFeed();
        },
        [this](core::Time now, const core::UdpStats& stats) {
            std::lock_guard lock(mutex_);
            analyzer_->advance(now); // timeouts and bitrates keep running while the input is quiet
            network_ = stats;
            afterFeed();
        },
        stop_);
    input->close();
    finishCapture();

    // A live input only ends on request; anything else is a socket error (already logged).
    const bool stopped = stop_.load();
    state_ = stopped ? SessionState::Stopped : SessionState::Failed;
    spdlog::info("Analysis {}: {}", stopped ? "stopped" : "ended with an error", source_);
}

void Session::runSrt(std::unique_ptr<core::SrtInput> input)
{
    input->run(
        [this](std::span<const std::uint8_t> ts, core::Time arrival, const core::SrtStats& stats) {
            std::lock_guard lock(mutex_);
            analyzer_->feed(ts, arrival);
            bytesRead_ += ts.size();
            srt_ = stats;
            afterFeed();
        },
        [this](core::Time now, const core::SrtStats& stats) {
            std::lock_guard lock(mutex_);
            analyzer_->advance(now); // a dropped connection raises the timeout alarms
            srt_ = stats;
            afterFeed();
        },
        stop_);
    input->close();
    finishCapture();

    const bool stopped = stop_.load();
    state_ = stopped ? SessionState::Stopped : SessionState::Failed;
    spdlog::info("Analysis {}: {}", stopped ? "stopped" : "ended with an error", source_);
}

std::uint8_t Session::streamTypeOf(core::Pid pid)
{
    if (streamTypesVersion_ != analyzer_->psiVersion()) {
        streamTypes_.fill(0);
        for (const auto& [num, prog] : analyzer_->programs())
            if (prog.pmt)
                for (const auto& es : prog.pmt->streams) streamTypes_[es.pid & 0x1FFF] = es.streamType;
        streamTypesVersion_ = analyzer_->psiVersion();
    }
    return streamTypes_[pid & 0x1FFF];
}

void Session::setCapture(std::optional<core::CaptureOptions> options)
{
    std::lock_guard lock(mutex_);
    captureOptions_ = std::move(options);
}

void Session::setPacketTap(PacketTap tap)
{
    std::lock_guard lock(mutex_);
    tap_ = std::move(tap);
}

void Session::setContentChecks(std::optional<video::ContentOptions> options)
{
    std::lock_guard lock(mutex_);
    contentOptions_ = options;
}

bool Session::contentActive() const
{
    std::lock_guard lock(mutex_);
    return content_ != nullptr;
}

bool Session::contentPicture(std::optional<core::Pid> pid, video::Picture& out, std::uint64_t number, core::Pid* shown) const
{
    std::lock_guard lock(mutex_);
    return content_ && content_->latestPicture(pid, out, number, shown);
}

void Session::afterFeed()
{
    if (capture_) capture_->advance(analyzer_->now());
    applyContent();
    sampleBitrates();
}

void Session::applyContent()
{
    if (!content_) return;
    findings_.clear();
    content_->takeFindings(findings_);
    for (auto& f : findings_) {
        if (f.raised)
            analyzer_->raiseContent(f.indicator, f.pid, std::move(f.detail));
        else
            analyzer_->clearContent(f.indicator, f.pid);
    }
}

void Session::finishCapture()
{
    std::lock_guard lock(mutex_);
    if (capture_) capture_->finish();
}

void Session::sampleBitrates()
{
    const core::Time now = analyzer_->now();
    if (now < nextSample_) return;
    BitrateSample s;
    s.time = now;
    s.total = analyzer_->bitrate();
    for (const auto& [pid, stats] : analyzer_->pids()) s.pids[pid] = stats.bitrate;
    pendingSamples_.push_back(std::move(s));
    if (pendingSamples_.size() > kMaxPending) pendingSamples_.pop_front();
    // Next sample one interval later; skip ahead if the clock jumped.
    nextSample_ += kSampleInterval;
    if (nextSample_ <= now) nextSample_ = now + kSampleInterval;
}

Snapshot Session::snapshot() const
{
    Snapshot s;
    s.state = state_.load();
    std::lock_guard lock(mutex_);
    s.source = source_;
    s.bytesRead = bytesRead_;
    s.sourceSize = sourceSize_;
    s.network = network_;
    s.srt = srt_;
    if (capture_) {
        s.captureEnabled = true;
        s.captureRecording = capture_->recording();
        s.captureClips = capture_->clipCount();
        s.captureHeldOff = capture_->heldOff();
    }
    if (content_) s.content = content_->status();
    s.contentNote = contentNote_;
    if (!analyzer_) return s;

    const core::Analyzer& a = *analyzer_;
    s.now = a.now();
    s.elapsed = a.elapsed();
    s.inSync = a.inSync();
    s.packetSize = a.packetSize();
    s.totalPackets = a.totalPackets();
    s.bytesSkipped = a.bytesSkipped();
    s.bitrate = a.bitrate();
    s.clockPid = a.clockPid();
    s.tsid = a.transportStreamId();
    s.networkPid = a.networkPid();
    for (std::size_t i = 0; i < core::kIndicatorCount; ++i) s.indicators[i] = a.indicator(static_cast<core::Indicator>(i));
    s.priority3 = a.options().priority3;
    s.priority3Active = a.priority3Active();
    s.siStandard = a.siStandard();
    s.siEvidence = a.siStandardEvidence();
    s.timeBase = timeBase_;
    s.activeAlarms = a.activeAlarms();
    s.pids = a.pids();
    s.programs = a.programs();
    s.services = a.services();
    s.dvbNetwork = a.network();
    s.ipMacTables = a.ipMacTables();
    s.cueCount = a.cueCount();
    return s;
}

void Session::drainAlarms(std::vector<core::AlarmEvent>& out)
{
    std::lock_guard lock(mutex_);
    out.insert(out.end(), std::make_move_iterator(pendingAlarms_.begin()), std::make_move_iterator(pendingAlarms_.end()));
    pendingAlarms_.clear();
}

void Session::drainErrors(std::vector<core::ErrorEvent>& out)
{
    std::lock_guard lock(mutex_);
    out.insert(out.end(), std::make_move_iterator(pendingErrors_.begin()), std::make_move_iterator(pendingErrors_.end()));
    pendingErrors_.clear();
}

void Session::drainClips(std::vector<core::CaptureClip>& out)
{
    std::lock_guard lock(mutex_);
    out.insert(out.end(), std::make_move_iterator(pendingClips_.begin()), std::make_move_iterator(pendingClips_.end()));
    pendingClips_.clear();
}

void Session::drainCues(std::vector<core::CueEvent>& out)
{
    std::lock_guard lock(mutex_);
    out.insert(out.end(), std::make_move_iterator(pendingCues_.begin()), std::make_move_iterator(pendingCues_.end()));
    pendingCues_.clear();
}

void Session::drainBitrateSamples(std::vector<BitrateSample>& out)
{
    std::lock_guard lock(mutex_);
    out.insert(out.end(), std::make_move_iterator(pendingSamples_.begin()),
               std::make_move_iterator(pendingSamples_.end()));
    pendingSamples_.clear();
}

} // namespace vid::app

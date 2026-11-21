#include "app/session.h"

#include <spdlog/spdlog.h>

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
    prepare(utf8(path), input->size(), analyzerOptions);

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
    prepare(core::toUrl(endpoint), 0, analyzerOptions);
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
    prepare(core::toUrl(endpoint), 0, analyzerOptions);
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

void Session::prepare(std::string source, std::uint64_t sourceSize, const core::AnalyzerOptions& analyzerOptions)
{
    std::lock_guard lock(mutex_);
    analyzer_ = std::make_unique<core::Analyzer>(analyzerOptions);
    analyzer_->setAlarmCallback([this](const core::AlarmEvent& e) {
        // Runs inside feed()/advance(), so mutex_ is already held by the worker.
        pendingAlarms_.push_back(e);
        if (pendingAlarms_.size() > kMaxPending) pendingAlarms_.pop_front();
    });
    source_ = std::move(source);
    sourceSize_ = sourceSize;
    bytesRead_ = 0;
    network_.reset();
    srt_.reset();
    pendingAlarms_.clear();
    pendingSamples_.clear();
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
            sampleBitrates();
            return analyzer_->now();
        },
        options, &stop_);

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
            sampleBitrates();
        },
        [this](core::Time now, const core::UdpStats& stats) {
            std::lock_guard lock(mutex_);
            analyzer_->advance(now); // timeouts and bitrates keep running while the input is quiet
            network_ = stats;
            sampleBitrates();
        },
        stop_);
    input->close();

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
            sampleBitrates();
        },
        [this](core::Time now, const core::SrtStats& stats) {
            std::lock_guard lock(mutex_);
            analyzer_->advance(now); // a dropped connection raises the timeout alarms
            srt_ = stats;
            sampleBitrates();
        },
        stop_);
    input->close();

    const bool stopped = stop_.load();
    state_ = stopped ? SessionState::Stopped : SessionState::Failed;
    spdlog::info("Analysis {}: {}", stopped ? "stopped" : "ended with an error", source_);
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
    if (!analyzer_) return s;

    const core::Analyzer& a = *analyzer_;
    s.now = a.now();
    s.inSync = a.inSync();
    s.packetSize = a.packetSize();
    s.totalPackets = a.totalPackets();
    s.bytesSkipped = a.bytesSkipped();
    s.bitrate = a.bitrate();
    s.clockPid = a.clockPid();
    s.tsid = a.transportStreamId();
    s.networkPid = a.networkPid();
    for (std::size_t i = 0; i < core::kIndicatorCount; ++i) s.indicators[i] = a.indicator(static_cast<core::Indicator>(i));
    s.activeAlarms = a.activeAlarms();
    s.pids = a.pids();
    s.programs = a.programs();
    return s;
}

void Session::drainAlarms(std::vector<core::AlarmEvent>& out)
{
    std::lock_guard lock(mutex_);
    out.insert(out.end(), std::make_move_iterator(pendingAlarms_.begin()), std::make_move_iterator(pendingAlarms_.end()));
    pendingAlarms_.clear();
}

void Session::drainBitrateSamples(std::vector<BitrateSample>& out)
{
    std::lock_guard lock(mutex_);
    out.insert(out.end(), std::make_move_iterator(pendingSamples_.begin()),
               std::make_move_iterator(pendingSamples_.end()));
    pendingSamples_.clear();
}

} // namespace vid::app

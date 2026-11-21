#pragma once
// Runs an input + analyzer on a worker thread and hands thread-safe snapshots to the UI.
// No UI code here.

#include "core/analyzer.h"
#include "core/file_input.h"
#include "core/srt_input.h"
#include "core/udp_input.h"

#include <atomic>
#include <deque>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace vid::app {

enum class SessionState { Idle, Running, Finished, Stopped, Failed };
const char* stateName(SessionState s);

// Everything the panels show, copied out under the session lock.
struct Snapshot {
    SessionState state = SessionState::Idle;
    std::string source; // file path (UTF-8) or URL (SRT passphrase masked)
    std::uint64_t bytesRead = 0;
    std::uint64_t sourceSize = 0;

    core::Time now{0};
    bool inSync = false;
    std::size_t packetSize = 0;
    std::uint64_t totalPackets = 0;
    std::uint64_t bytesSkipped = 0;
    double bitrate = 0.0;
    std::optional<core::Pid> clockPid;
    std::optional<std::uint16_t> tsid;
    std::optional<core::Pid> networkPid;

    std::array<core::IndicatorStats, core::kIndicatorCount> indicators{};
    std::vector<core::ActiveAlarm> activeAlarms;
    std::map<core::Pid, core::PidStats> pids;
    std::map<std::uint16_t, core::ProgramInfo> programs;

    std::optional<core::UdpStats> network; // set for UDP/RTP inputs
    std::optional<core::SrtStats> srt;     // set for SRT inputs
};

// One bitrate sample, taken once per second of stream time.
struct BitrateSample {
    core::Time time{0};
    double total = 0.0;
    std::map<core::Pid, double> pids;
};

class Session {
public:
    Session() = default;
    ~Session();
    Session(const Session&) = delete;
    Session& operator=(const Session&) = delete;

    // Stops any running analysis, then analyzes `path` on a worker thread.
    bool startFile(const std::filesystem::path& path, const core::FileRunOptions& options,
                   const core::AnalyzerOptions& analyzerOptions = {}, std::string* error = nullptr);
    // Stops any running analysis, then receives from `endpoint` until stopped. The
    // socket is opened here, so bind/join errors are reported immediately. Uses the
    // arrival-time clock.
    bool startUdp(const core::UdpEndpoint& endpoint, core::AnalyzerOptions analyzerOptions = {},
                  std::string* error = nullptr);
    // Same for SRT. A listener binds here; a caller connects (and reconnects) on the
    // worker, so an unreachable peer is a state shown in the stats, not an error.
    bool startSrt(const core::SrtEndpoint& endpoint, core::AnalyzerOptions analyzerOptions = {},
                  std::string* error = nullptr);
    void stop(); // requests a stop and waits for the worker

    SessionState state() const { return state_.load(); }
    Snapshot snapshot() const;

    // Move out alarm transitions / bitrate samples produced since the last call.
    void drainAlarms(std::vector<core::AlarmEvent>& out);
    void drainBitrateSamples(std::vector<BitrateSample>& out);

private:
    void prepare(std::string source, std::uint64_t sourceSize, const core::AnalyzerOptions& analyzerOptions);
    void runFile(std::unique_ptr<core::FileInput> input, core::FileRunOptions options);
    void runUdp(std::unique_ptr<core::UdpInput> input);
    void runSrt(std::unique_ptr<core::SrtInput> input);
    void sampleBitrates(); // caller holds mutex_

    mutable std::mutex mutex_; // guards everything below except state_/stop_
    std::unique_ptr<core::Analyzer> analyzer_;
    std::string source_;
    std::uint64_t sourceSize_ = 0;
    std::uint64_t bytesRead_ = 0;
    std::optional<core::UdpStats> network_;
    std::optional<core::SrtStats> srt_;
    std::deque<core::AlarmEvent> pendingAlarms_;
    std::deque<BitrateSample> pendingSamples_;
    core::Time nextSample_{0};

    std::atomic<SessionState> state_{SessionState::Idle};
    std::atomic<bool> stop_{false};
    std::thread worker_;
};

} // namespace vid::app

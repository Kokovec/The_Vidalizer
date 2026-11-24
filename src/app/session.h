#pragma once
// Runs an input + analyzer on a worker thread and hands thread-safe snapshots to the UI.
// No UI code here.

#include "core/analyzer.h"
#include "core/capture.h"
#include "core/file_input.h"
#include "core/srt_input.h"
#include "core/udp_input.h"
#include "video/content.h"

#include <array>
#include <atomic>
#include <deque>
#include <filesystem>
#include <functional>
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
    core::Time elapsed{0}; // Analyzer::elapsed(): for the duration and average bitrates
    bool inSync = false;
    std::size_t packetSize = 0;
    std::uint64_t totalPackets = 0;
    std::uint64_t bytesSkipped = 0;
    double bitrate = 0.0;
    std::optional<core::Pid> clockPid;
    std::optional<std::uint16_t> tsid;
    std::optional<core::Pid> networkPid;

    std::array<core::IndicatorStats, core::kIndicatorCount> indicators{};
    core::Priority3Mode priority3 = core::Priority3Mode::Auto; // TR 101 290 Priority 3 (DVB SI) setting
    bool priority3Active = false;                             // ... and whether it is being checked now
    core::SiStandard siStandard = core::SiStandard::Unknown;
    std::string siEvidence; // what siStandard rests on: "NIT, SDT, EIT, TDT/TOT"
    std::string timeBase;  // what stream time comes from: "PCR", "packet arrival time", an estimate
    std::vector<core::ActiveAlarm> activeAlarms;
    std::map<core::Pid, core::PidStats> pids;
    std::map<std::uint16_t, core::ProgramInfo> programs;
    std::map<std::uint16_t, core::SdtService> services; // from the SDT actual
    std::optional<core::NetworkInfo> dvbNetwork;        // from the NIT actual
    std::vector<core::IpMacTable> ipMacTables;          // INTs

    std::optional<core::UdpStats> network; // set for UDP/RTP inputs
    std::optional<core::SrtStats> srt;     // set for SRT inputs

    bool captureEnabled = false;
    bool captureRecording = false; // a clip is being recorded now
    std::size_t captureClips = 0;
    std::uint64_t captureHeldOff = 0; // repeats of an alarm captured less than the hold-off ago

    // Content checks (black, frozen, silence, loudness, captions): set while they run.
    std::optional<video::ContentStatus> content;
    std::uint64_t cueCount = 0; // SCTE 35 messages received
    std::string contentNote; // why they don't run ("off", "the file isn't read in real time")
};

// One bitrate sample, taken once per second of stream time.
struct BitrateSample {
    core::Time time{0};
    double total = 0.0;
    std::map<core::Pid, double> pids;
};

class Session {
public:
    // Every TS packet (188 bytes) with its PID, the PID's stream_type from the PMTs
    // (0 if it isn't an elementary stream there) and its time, on the worker thread.
    using PacketTap = std::function<void(std::span<const std::uint8_t> packet, core::Pid pid,
                                         std::uint8_t streamType, core::Time time)>;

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

    // Error capture for the next analysis started (nullopt = off).
    void setCapture(std::optional<core::CaptureOptions> options);
    // Content checks for the next analysis started (nullopt = off). They decode every
    // video and audio stream, so they run only on real-time inputs (network, or a
    // file paced at its rate): a file read at full speed outruns the decoders.
    void setContentChecks(std::optional<video::ContentOptions> options);
    // Whether this run's content checks are running (decoding every stream).
    bool contentActive() const;
    // The newest picture the content checks analysed on `pid` (nullopt: the first video
    // stream), if newer than `number`; `shown` gets its PID.
    bool contentPicture(std::optional<core::Pid> pid, video::Picture& out, std::uint64_t number,
                        core::Pid* shown = nullptr) const;
    // Takes effect immediately, also during an analysis. Keep it quick.
    void setPacketTap(PacketTap tap);

    SessionState state() const { return state_.load(); }
    Snapshot snapshot() const;

    // Move out alarm transitions / bitrate samples produced since the last call.
    void drainAlarms(std::vector<core::AlarmEvent>& out);
    // Every error occurrence (not just alarm changes), oldest first; at most the last
    // kMaxPendingErrors are kept if the caller falls behind.
    void drainErrors(std::vector<core::ErrorEvent>& out);
    static constexpr std::size_t kMaxPendingErrors = 100000;
    void drainBitrateSamples(std::vector<BitrateSample>& out);
    void drainClips(std::vector<core::CaptureClip>& out);
    void drainCues(std::vector<core::CueEvent>& out); // SCTE 35 messages

private:
    void prepare(std::string source, std::uint64_t sourceSize, const core::AnalyzerOptions& analyzerOptions,
                 bool realtime);
    void runFile(std::unique_ptr<core::FileInput> input, core::FileRunOptions options);
    void runUdp(std::unique_ptr<core::UdpInput> input);
    void runSrt(std::unique_ptr<core::SrtInput> input);
    void afterFeed();      // caller holds mutex_: capture timing, bitrate samples
    void sampleBitrates(); // caller holds mutex_
    void finishCapture();
    void applyContent(); // caller holds mutex_: streams to decode, findings into the analyzer
    std::uint8_t streamTypeOf(core::Pid pid); // caller holds mutex_; from the current PMTs

    mutable std::mutex mutex_; // guards everything below except state_/stop_
    std::unique_ptr<core::Analyzer> analyzer_;
    std::string source_;
    std::uint64_t sourceSize_ = 0;
    std::uint64_t bytesRead_ = 0;
    std::optional<core::UdpStats> network_;
    std::optional<core::SrtStats> srt_;
    std::string timeBase_;
    std::deque<core::AlarmEvent> pendingAlarms_;
    std::deque<core::ErrorEvent> pendingErrors_;
    std::deque<BitrateSample> pendingSamples_;
    std::optional<core::CaptureOptions> captureOptions_;
    std::unique_ptr<core::ErrorCapture> capture_;
    std::deque<core::CaptureClip> pendingClips_;
    std::deque<core::CueEvent> pendingCues_;
    std::optional<video::ContentOptions> contentOptions_;
    std::unique_ptr<video::ContentMonitor> content_;
    std::string contentNote_;
    std::uint64_t contentPsiVersion_ = ~0ull;
    std::vector<video::ContentFinding> findings_; // scratch
    PacketTap tap_;
    std::array<std::uint8_t, 8192> streamTypes_{}; // per PID, rebuilt when the PSI changes
    std::uint64_t streamTypesVersion_ = ~0ull;
    core::Time nextSample_{0};

    std::atomic<SessionState> state_{SessionState::Idle};
    std::atomic<bool> stop_{false};
    std::thread worker_;
};

} // namespace vid::app

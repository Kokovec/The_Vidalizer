#pragma once

#include "core/pcr_clock.h"
#include "core/psi.h"
#include "core/scte35.h"
#include "core/section.h"
#include "core/si.h"
#include "core/tr101290.h"
#include "core/ts_framer.h"

#include <array>
#include <bitset>
#include <set>
#include <tuple>
#include <deque>
#include <functional>
#include <map>
#include <optional>
#include <span>
#include <vector>

namespace vid::core {

using namespace std::chrono_literals;

enum class ClockSource {
    Pcr,        // stream time from PCR (files read faster than real time)
    Arrival,    // timestamps passed to feed() (live network inputs)
    PacketRate, // packet position / packetRate: files without PCR (rate from TDT/TOT, or given)
};

enum class Priority3Mode : std::uint8_t { Auto, On, Off };
const char* priority3ModeName(Priority3Mode m); // "auto", "on", "off"

struct AnalyzerOptions {
    ClockSource clock = ClockSource::Pcr;
    double packetRate = 0.0; // packets per second, for ClockSource::PacketRate
    Time patInterval = 500ms;  // 1.3: max gap between PAT sections
    Time pmtInterval = 500ms;  // 1.5: max gap between PMT sections on each PMT PID
    Time pidTimeout = 5s;      // 1.6: "user specified period" for referenced PIDs
    Time pcrRepetition = 40ms;          // 2.3a: max gap between PCRs on a PCR PID
    Time pcrDiscontinuity = 100ms;      // 2.3b: a larger jump (or any backwards) needs the discontinuity flag
    Time pcrAccuracy = 500ns;           // 2.4: max PCR error (constant-bitrate streams)
    Time ptsInterval = 700ms;           // 2.5: max gap between PTSs on a video/audio PID

    // Priority 3: DVB SI. Non-DVB streams (ATSC, plain ffmpeg output) don't carry
    // NIT/EIT/TDT and would fail these checks throughout. Auto checks them only while
    // the stream is judged DVB (siStandard()).
    Priority3Mode priority3 = Priority3Mode::Auto;
    Time standardDecideAfter = 10s; // no DVB/ATSC/ISDB tables for this long: SiStandard::None
    // DVB tables that ISDB shares (NIT, EIT, TDT/TOT) make the stream DVB only after
    // this long without a BIT or ISDB NIT descriptors (both come about every second).
    Time isdbGrace = 1500ms;
    Time siMinInterval = 25ms;          // 3.1/3.5/3.6/3.7/3.8: the same section again sooner is an error
    Time nitInterval = 10s;             // 3.1a/b
    Time sdtActualInterval = 2s;        // 3.5a
    Time sdtOtherInterval = 10s;        // 3.5b
    Time eitActualInterval = 2s;        // 3.6a (EIT p/f actual)
    Time eitOtherInterval = 10s;        // 3.6b (EIT p/f other)
    Time tdtInterval = 30s;             // 3.8
    Time unreferencedTimeout = 500ms;   // 3.4a
    Time bitrateWindow = 1s;
    Time alarmClearDelay = 1s; // one-off errors (CC, sync byte, ...) clear after this long without a repeat
    std::size_t maxEvents = 10000; // oldest error events are dropped beyond this
};

struct PidStats {
    Pid pid = 0;
    std::uint64_t packets = 0;
    std::uint64_t ccErrors = 0;
    std::uint64_t transportErrors = 0; // packets with transport_error_indicator set
    std::uint64_t scrambledPackets = 0;
    std::uint64_t pcrCount = 0;
    std::uint64_t crcErrors = 0;
    std::uint64_t malformed = 0;
    Time firstSeen{0};
    Time lastSeen{0};
    double bitrate = 0.0; // bits/s over the last complete window

    // PCR PIDs (2.3, 2.4)
    Time pcrIntervalMax{0};             // largest gap between consecutive PCRs (by PCR value)
    std::optional<double> pcrAccuracyNs; // largest |PCR error| seen; unset if never measured (VBR)
    bool pcrConstantRate = false;        // the stream looked constant-bitrate at the last PCR
};

struct ProgramInfo {
    std::uint16_t programNumber = 0;
    Pid pmtPid = 0;
    std::optional<Pmt> pmt;
};

// Single-threaded MPEG-TS analysis engine: feed raw bytes, read results.
class Analyzer : private FramerListener {
public:
    using ErrorCallback = std::function<void(const ErrorEvent&)>;
    using AlarmCallback = std::function<void(const AlarmEvent&)>;
    // Every packet (first 188 bytes, so 204-byte packets lose their RS parity),
    // with its PID and time, before it's checked: an error it causes is reported
    // after the packet itself.
    using PacketCallback = std::function<void(std::span<const std::uint8_t> packet, Pid pid, Time time)>;
    using CueCallback = std::function<void(const CueEvent&)>;

    explicit Analyzer(AnalyzerOptions options = {});

    // Raw bytes from any input. `arrival` is used only with ClockSource::Arrival.
    void feed(std::span<const std::uint8_t> bytes, Time arrival = Time{0});

    // The whole input has been fed (a file read to its end): conclusions that wait for
    // more data become final (a stream with no SI tables at all is SiStandard::None).
    void endOfInput();

    // ClockSource::Arrival only: let time pass without data, so timeouts (PAT, PMT,
    // PID) and bitrates still update when a live input goes quiet. No-op otherwise
    // or before the first packet.
    void advance(Time arrival);

    // Called synchronously from feed(), on the feeding thread.
    void setErrorCallback(ErrorCallback cb) { onError_ = std::move(cb); }
    void setAlarmCallback(AlarmCallback cb) { onAlarm_ = std::move(cb); }
    void setPacketCallback(PacketCallback cb) { onPacket_ = std::move(cb); }
    // SCTE 35 cue messages (splice_info_section on PIDs with stream_type 0x86).
    void setCueCallback(CueCallback cb) { onCue_ = std::move(cb); }
    const std::deque<CueEvent>& cues() const { return cues_; } // the latest kMaxCues
    std::uint64_t cueCount() const { return cueCount_; }
    static constexpr std::size_t kMaxCues = 1000;

    std::vector<ActiveAlarm> activeAlarms() const;

    // Content checks (kContentChecks), judged outside the analyzer on decoded pictures
    // and sound: a condition alarm on `pid` raised now (one error), or its end. Call
    // on the feeding thread, between feed()s.
    void raiseContent(Indicator i, Pid pid, std::string detail);
    void clearContent(Indicator i, Pid pid);

    const AnalyzerOptions& options() const { return options_; }
    Time now() const { return now_; }
    // The time the input spans: now(), plus (PCR clock) flagged forward PCR steps the
    // clock didn't take. For the duration and average bitrates.
    Time elapsed() const { return options_.clock == ClockSource::Pcr ? pcrClock_.elapsed() : now_; }
    bool inSync() const { return framer_.locked(); }
    std::size_t packetSize() const { return framer_.packetSize(); }
    std::uint64_t totalPackets() const { return totalPackets_; }
    // Packets with transport_error_indicator set. Their header can't be trusted,
    // so they count here and for 2.1 but not towards any PID.
    std::uint64_t transportErrorPackets() const { return transportErrorPackets_; }
    std::uint64_t bytesSkipped() const { return framer_.bytesSkipped(); }
    double bitrate() const { return totalBitrate_; }
    std::optional<Pid> clockPid() const { return pcrClock_.pid(); }

    const IndicatorStats& indicator(Indicator i) const { return indicators_[static_cast<std::size_t>(i)]; }
    const std::deque<ErrorEvent>& events() const { return events_; }

    const std::map<Pid, PidStats>& pids() const { return pidStats_; }
    std::optional<std::uint16_t> transportStreamId() const { return tsid_; }
    std::optional<Pid> networkPid() const { return networkPid_; }
    const std::map<std::uint16_t, ProgramInfo>& programs() const { return programs_; }
    // Changes whenever programs() does (a new PAT or PMT version).
    std::uint64_t psiVersion() const { return psiVersion_; }
    // Service names and types from the SDT actual, by service_id (= program number).
    const std::map<std::uint16_t, SdtService>& services() const { return services_; }
    // The network from the NIT actual (name, delivery systems), once one arrived.
    const std::optional<NetworkInfo>& network() const { return network_; }
    // IP/MAC Notification Tables, from PIDs the PMTs mark as INT (data_broadcast_id 0x000B),
    // one per PID and platform, sections merged.
    std::vector<IpMacTable> ipMacTables() const;

    // The SI standard, from the tables seen so far, and what it rests on
    // ("NIT, EIT, TDT/TOT"; "PSIP on PID 0x1FFB"; "SDT only"; ...).
    SiStandard siStandard() const;
    std::string siStandardEvidence() const;
    // Priority 3 errors are reported: On, or Auto while the stream is DVB.
    bool priority3Active() const;

private:
    struct PidState {
        int lastCc = -1;
        int duplicates = 0;
        std::uint64_t windowPackets = 0;
        SectionAssembler sections;
    };
    // 2.3 / 2.4 per PCR PID.
    struct PcrState {
        std::optional<std::uint64_t> last; // 27 MHz
        std::uint64_t lastPacket = 0;      // totalPackets_ at that PCR
        Time lastTime{0};                  // now_ at that PCR
        std::uint64_t unwrapped = 0;       // last PCR, unwrapped (continues past 2^33 wrap)
        // Least-squares fit of PCR against packet position over the last ~1 s, for 2.4.
        struct Point {
            double packet; // packets since the window origin
            double ticks;  // 27 MHz since the window origin
        };
        std::deque<Point> window;
        std::uint64_t originPacket = 0;
        std::uint64_t originTicks = 0;
    };
    enum class CcResult { Ok, Duplicate, Error };

    // FramerListener
    void onPacket(std::span<const std::uint8_t> packet) override;
    void onSyncAcquired(std::size_t packetSize) override;
    void onSyncByteError() override;
    void onSyncLost() override;

    CcResult checkContinuity(const TsPacket& p, PidState& st, PidStats& stats);
    void onSection(Pid pid, std::span<const std::uint8_t> section);
    bool isSectionPid(Pid pid) const; // PSI/SI PIDs whose sections are reassembled (CRC checks)
    void checkPcr(const TsPacket& p, PidStats& stats);
    void checkPcrAccuracy(Pid pid, PcrState& st, PidStats& stats);
    void checkPes(const TsPacket& p);
    void checkSi(Pid pid, const SectionHeader& h);       // Priority 3, on each valid SI section
    void checkEitPf(const SectionHeader& h);             // 3.6c
    void checkPriority3Timers();
    void rebuildReferenced();                            // 3.4a
    bool psiComplete() const;                            // PAT and every PMT received
    Pid nitPid() const { return networkPid_.value_or(Pid{0x0010}); }
    void handlePat(std::span<const std::uint8_t> section, const SectionHeader& h);
    void commitPat();
    void handlePmt(Pid pid, std::span<const std::uint8_t> section);
    void rebuildPidDeadlines();
    void checkTimers();
    void updateBitrates();
    void tick(); // per-packet tail: bitrate window and timers
    // Event errors are one-off; condition errors stay active until clearCondition().
    enum class ErrorKind { Event, Condition };
    void raise(Indicator i, std::optional<Pid> pid, std::string detail, ErrorKind kind = ErrorKind::Event);
    void clearCondition(Indicator i, std::optional<Pid> pid);
    void expireAlarms();
    bool isPmtPid(Pid pid) const { return pmtDeadlines_.contains(pid); }

    struct AlarmState {
        Time raisedAt{0};
        Time lastError{0};
        std::optional<Time> lastEventError; // most recent Event-kind error
        bool conditionActive = false;
        std::uint64_t errors = 0;
        std::string detail;
    };
    using AlarmKey = std::pair<Indicator, int>; // pid, or -1 for stream-wide
    static AlarmKey alarmKey(Indicator i, std::optional<Pid> pid) { return {i, pid ? int{*pid} : -1}; }
    void emitAlarm(AlarmTransition t, const AlarmKey& key, const AlarmState& st);

    AnalyzerOptions options_;
    TsFramer framer_;
    PcrClock pcrClock_;
    double clockNsPerPacket_ = 0.0; // the clock's packet rate before the current packet (2.3b)
    std::optional<std::uint64_t> lastNullPacket_; // totalPackets_ at the last null packet (2.4: constant rate)
    Time arrival_{0};
    Time now_{0};
    bool started_ = false;
    bool everSynced_ = false;
    bool clockLogged_ = false;
    std::uint64_t totalPackets_ = 0;
    std::uint64_t transportErrorPackets_ = 0;

    std::array<IndicatorStats, kIndicatorCount> indicators_{};
    std::deque<ErrorEvent> events_;
    std::map<AlarmKey, AlarmState> alarms_; // active alarms only
    ErrorCallback onError_;
    AlarmCallback onAlarm_;
    PacketCallback onPacket_;
    CueCallback onCue_;
    std::deque<CueEvent> cues_;
    std::uint64_t cueCount_ = 0;
    std::map<Pid, Pid> cuePids_; // SCTE 35 PIDs from the PMTs -> their program's PCR PID
    void handleCue(Pid pid, std::span<const std::uint8_t> section);

    std::map<Pid, PidStats> pidStats_;
    std::map<Pid, PidState> pidState_;

    // Bitrate window
    Time windowStart_{0};
    std::uint64_t windowPackets_ = 0;
    double totalBitrate_ = 0.0;

    // PSI
    std::optional<std::uint16_t> tsid_;
    std::optional<Pid> networkPid_;
    std::map<std::uint16_t, ProgramInfo> programs_;
    std::uint64_t psiVersion_ = 0;
    std::map<std::uint16_t, SdtService> services_;
    std::optional<NetworkInfo> network_;

    // SI standard evidence (siStandard()).
    struct StandardEvidence {
        bool nit = false, eit = false, time = false, rst = false; // DVB
        bool sdt = false;                                          // not decisive alone
        bool psip = false, ga94 = false;                           // ATSC
        bool bit = false, isdbNit = false;                         // ISDB
        // NIT, EIT and TDT/TOT are also ISDB's: they only make the stream DVB once
        // isdbGrace has passed with no ISDB sign (an RST is DVB's alone).
        std::optional<Time> dvbTablesSince;
        bool dvbConfirmed = false; // the grace passed (latched)
    } evidence_;
    Time startTime_{0};
    SiStandard loggedStandard_ = SiStandard::Unknown;
    bool inputEnded_ = false;
    void noteStandard(Pid pid, std::uint8_t tableId);
    void logStandard(); // logs siStandard() when it changes; settles held_
    bool priority3Tentative() const; // Auto, DVB tables seen, but not yet known not to be ISDB
    struct HeldP3 {                  // a Priority 3 raise or clear while priority3Tentative()
        Time time;
        bool raise;
        Indicator indicator;
        std::optional<Pid> pid;
        std::string detail;
        ErrorKind kind;
    };
    std::vector<HeldP3> held_;
    std::set<Pid> intPids_;                                                     // INT PIDs from the PMTs
    std::map<std::tuple<Pid, std::uint32_t, std::uint8_t>, IpMacTable> intSections_; // (PID, platform, section)
    struct PendingPat {
        std::uint8_t version = 0xFF;
        std::uint8_t lastSection = 0;
        std::uint16_t tsid = 0;
        std::map<std::uint8_t, std::vector<PatEntry>> sections;
    } pendingPat_;
    std::optional<std::uint8_t> patVersion_;

    // TR 101 290 timers (deadline = time by which the next occurrence is due)
    Time patDeadline_{0};
    std::map<Pid, Time> pmtDeadlines_; // per PMT PID referenced by the PAT
    std::map<Pid, Time> pidDeadlines_; // per PID referenced by the PMTs
    Time nextTimerCheck_{0};

    // Priority 2
    std::map<Pid, PcrState> pcr_;         // per PCR PID referenced by the PMTs (2.3, 2.4)
    std::map<Pid, std::uint8_t> esTypes_; // video/audio PIDs from the PMTs, for 2.5
    std::map<Pid, Time> ptsDeadlines_;    // from each such PID's first PES start (2.5)

    // PES checks (not TR 101 290), per PID the PMTs say carries PES.
    struct PesState {
        bool active = false;                  // inside a PES whose start was seen intact
        std::size_t declared = 0;             // PES_packet_length (0 = unbounded)
        std::size_t received = 0;             // bytes after the length field so far
        std::optional<std::uint64_t> lastDts; // decode time (DTS, else PTS) of the last PES, 90 kHz
        bool orderChecked = false;            // video/audio: decode time order is checked
    };
    std::map<Pid, PesState> pes_;
    void checkPesStructure(const TsPacket& p, PesState& st, bool ccBroken);
    bool catSeen_ = false;                // 2.6
    Time nextCatError_{0};

    // Priority 3
    struct SiKey {
        Pid pid;
        std::uint8_t tableId;
        std::uint16_t extension;
        std::uint8_t section;
        auto operator<=>(const SiKey&) const = default;
    };
    std::map<SiKey, Time> siLastSeen_;            // per section, for the 25 ms and maximum-interval rules
    Time nitActualDeadline_{0}, sdtActualDeadline_{0}, eitActualDeadline_{0}, tdtDeadline_{0};
    std::optional<Time> nitOtherDeadline_, sdtOtherDeadline_, eitOtherDeadline_; // once seen
    struct EitPf {
        Time firstSeen{0};
        std::optional<Time> section[2];
    };
    std::map<std::uint16_t, EitPf> eitPf_;        // per service_id (3.6c)
    std::bitset<8192> referenced_;                 // 3.4a: PIDs the PAT/PMTs/CAT refer to
    std::vector<Pid> catEmmPids_;
    std::map<Pid, Time> unreferenced_;             // PID -> next time to raise (first seen + timeout)
};

} // namespace vid::core

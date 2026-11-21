#include "core/analyzer.h"

#include "core/log.h"

#include <algorithm>
#include <cmath>
#include <format>

namespace vid::core {

namespace {
constexpr Time kTimerResolution = 10ms;
constexpr Pid kCatPid = 0x0001;
constexpr Time kCatErrorRepeat = 1s;       // 2.6: scrambled packets without a CAT, at most once a second
constexpr double kAccuracyWindowTicks = 27e6; // 2.4: fit over the last 1 s of PCRs
constexpr std::size_t kAccuracyMinPcrs = 10;
constexpr double kConstantRateTolerance = 0.02; // 2.4: interval rates within 2% of the fit = constant bitrate

double toNs(Time t) { return static_cast<double>(std::chrono::duration_cast<std::chrono::nanoseconds>(t).count()); }

long long toMs(Time t) { return std::chrono::duration_cast<std::chrono::milliseconds>(t).count(); }
double toSec(Time t) { return std::chrono::duration<double>(t).count(); }
} // namespace

Analyzer::Analyzer(AnalyzerOptions options) : options_(options), framer_(*this) {}

void Analyzer::feed(std::span<const std::uint8_t> bytes, Time arrival)
{
    arrival_ = arrival;
    framer_.push(bytes);
}

void Analyzer::advance(Time arrival)
{
    if (options_.clock != ClockSource::Arrival || !started_ || arrival <= now_) return;
    now_ = arrival;
    if (now_ - windowStart_ >= options_.bitrateWindow) updateBitrates();
    checkTimers();
    nextTimerCheck_ = now_ + kTimerResolution;
}

// ---------------------------------------------------------------------------
// Framing / sync (1.1, 1.2)
// ---------------------------------------------------------------------------

void Analyzer::onSyncAcquired(std::size_t packetSize)
{
    if (!everSynced_)
        coreLog()->info("Sync acquired: {}-byte packets", packetSize);
    else
        coreLog()->info("Sync regained at {:.3f} s: {}-byte packets", toSec(now_), packetSize);
    everSynced_ = true;
    clearCondition(Indicator::TsSyncLoss, std::nullopt);
}

void Analyzer::onSyncByteError()
{
    raise(Indicator::SyncByteError, std::nullopt, "sync byte is not 0x47");
}

void Analyzer::onSyncLost()
{
    coreLog()->warn("Sync lost at {:.3f} s", toSec(now_));
    raise(Indicator::TsSyncLoss, std::nullopt, "2 consecutive corrupted sync bytes", ErrorKind::Condition);
    // Continuity can't be judged across a sync loss.
    for (auto& [pid, st] : pidState_) {
        st.lastCc = -1;
        st.duplicates = 0;
        st.sections.reset();
    }
    // Nor PCR intervals or positions (bytes were skipped while hunting).
    for (auto& [pid, st] : pcr_) {
        st.last.reset();
        st.window.clear();
    }
}

// ---------------------------------------------------------------------------
// Per-packet processing
// ---------------------------------------------------------------------------

void Analyzer::onPacket(std::span<const std::uint8_t> raw)
{
    const TsPacket p = parsePacket(raw);
    ++totalPackets_;

    now_ = options_.clock == ClockSource::Pcr
               ? pcrClock_.onPacket(p.pid, p.malformed ? std::nullopt : p.af.pcr, p.af.discontinuity)
               : arrival_;
    if (!clockLogged_ && options_.clock == ClockSource::Pcr && pcrClock_.pid()) {
        clockLogged_ = true;
        coreLog()->debug("Stream clock follows PCR on PID {:#06x}", *pcrClock_.pid());
    }
    if (!started_) {
        started_ = true;
        windowStart_ = now_;
        patDeadline_ = now_ + options_.patInterval;
        nextTimerCheck_ = now_;
    }

    if (onPacket_) onPacket_(raw.first(kTsPacketSize), p.pid, now_);

    auto [statsIt, inserted] = pidStats_.try_emplace(p.pid);
    PidStats& stats = statsIt->second;
    if (inserted) {
        stats.pid = p.pid;
        stats.firstSeen = now_;
    }
    PidState& st = pidState_[p.pid];

    ++stats.packets;
    stats.lastSeen = now_;
    ++st.windowPackets;
    ++windowPackets_;
    if (p.scrambling) ++stats.scrambledPackets;
    if (p.af.pcr) ++stats.pcrCount;
    if (p.malformed) ++stats.malformed;
    if (p.transportError) { // 2.1
        ++stats.transportErrors;
        raise(Indicator::TransportError, p.pid, "transport_error_indicator set");
    }

    const CcResult cc = checkContinuity(p, st, stats);

    const bool pmtPid = isPmtPid(p.pid);
    if (p.scrambling) {
        if (p.pid == kPatPid)
            raise(Indicator::PatError, p.pid, "PID 0x0000 is scrambled");
        else if (pmtPid)
            raise(Indicator::PmtError, p.pid, "PMT PID is scrambled");
        // 2.6: scrambled packets need a CAT to say how to descramble them.
        if (!catSeen_ && now_ >= nextCatError_) {
            raise(Indicator::CatError, kCatPid, std::format("scrambled packets (PID 0x{:04X}) but no CAT", p.pid),
                  ErrorKind::Condition);
            nextCatError_ = now_ + kCatErrorRepeat;
        }
    }

    if (p.af.pcr && !p.malformed && pcr_.contains(p.pid)) checkPcr(p, stats);
    if (p.pusi && p.hasPayload() && !p.malformed && esTypes_.contains(p.pid)) {
        if (p.scrambling) // the PES header is scrambled too: its PTS can't be judged
            ptsDeadlines_[p.pid] = now_ + options_.ptsInterval;
        else
            checkPes(p);
    }

    if (auto d = pidDeadlines_.find(p.pid); d != pidDeadlines_.end()) {
        d->second = now_ + options_.pidTimeout;
        if (!alarms_.empty()) clearCondition(Indicator::PidError, p.pid);
    }

    if (isSectionPid(p.pid) && cc != CcResult::Duplicate && !p.malformed && p.scrambling == 0 && !p.transportError) {
        const Pid pid = p.pid;
        st.sections.push(p, [this, pid](std::span<const std::uint8_t> s) { onSection(pid, s); });
    }

    if (now_ - windowStart_ >= options_.bitrateWindow) updateBitrates();
    if (now_ >= nextTimerCheck_) {
        checkTimers();
        nextTimerCheck_ = now_ + kTimerResolution;
    }
}

// 1.4: CC must increment by 1 per packet with payload. One duplicate is allowed;
// packets without payload and the null PID are not checked; a set
// discontinuity_indicator allows any value.
Analyzer::CcResult Analyzer::checkContinuity(const TsPacket& p, PidState& st, PidStats& stats)
{
    if (p.pid == kNullPid || !p.hasPayload() || p.malformed) return CcResult::Ok;

    if (st.lastCc < 0 || p.af.discontinuity) {
        st.lastCc = p.cc;
        st.duplicates = 0;
        return CcResult::Ok;
    }
    if (p.cc == ((st.lastCc + 1) & 0x0F)) {
        st.lastCc = p.cc;
        st.duplicates = 0;
        return CcResult::Ok;
    }
    if (p.cc == st.lastCc) {
        if (++st.duplicates > 1) {
            ++stats.ccErrors;
            raise(Indicator::ContinuityCountError, p.pid,
                  std::format("packet with CC {} occurs more than twice", p.cc));
        }
        return CcResult::Duplicate;
    }

    ++stats.ccErrors;
    raise(Indicator::ContinuityCountError, p.pid,
          std::format("expected CC {}, got {}", (st.lastCc + 1) & 0x0F, p.cc));
    st.lastCc = p.cc;
    st.duplicates = 0;
    st.sections.reset();
    return CcResult::Error;
}

// ---------------------------------------------------------------------------
// PSI (1.3, 1.5)
// ---------------------------------------------------------------------------

// 2.2 covers the CAT, PAT, PMT, NIT, EIT, BAT, SDT and TOT.
bool Analyzer::isSectionPid(Pid pid) const
{
    return pid == kPatPid || pid == kCatPid || isPmtPid(pid) || pid == 0x0010 || pid == 0x0011 || pid == 0x0012 ||
           pid == 0x0014 || (networkPid_ && pid == *networkPid_);
}

void Analyzer::onSection(Pid pid, std::span<const std::uint8_t> section)
{
    const auto h = parseSectionHeader(section);
    if (!h) return;
    // Long-form sections carry a CRC_32; so does the TOT (table_id 0x73), though it's
    // short-form. The TDT (0x70) has none.
    const bool hasCrc = h->syntaxIndicator || h->tableId == 0x73;
    if (hasCrc && !sectionCrcValid(section)) { // 2.2; the section is not used
        ++pidStats_[pid].crcErrors;
        raise(Indicator::CrcError, pid, std::format("CRC error in a section with table_id 0x{:02X}", h->tableId));
        return;
    }

    if (pid == kCatPid) { // 2.6
        if (h->tableId != 0x01) {
            raise(Indicator::CatError, pid, std::format("table_id 0x{:02X} on PID 0x0001", h->tableId));
        } else {
            catSeen_ = true;
            clearCondition(Indicator::CatError, kCatPid);
        }
        return;
    }

    if (pid == kPatPid) {
        if (h->tableId != 0x00) {
            raise(Indicator::PatError, pid, std::format("table_id 0x{:02X} on PID 0x0000", h->tableId));
            return;
        }
        patDeadline_ = now_ + options_.patInterval;
        clearCondition(Indicator::PatError, kPatPid);
        handlePat(section, *h);
        return;
    }

    if (isPmtPid(pid) && h->tableId == 0x02) {
        pmtDeadlines_[pid] = now_ + options_.pmtInterval;
        clearCondition(Indicator::PmtError, pid);
        if (h->currentNext) handlePmt(pid, section);
    }
}

void Analyzer::handlePat(std::span<const std::uint8_t> section, const SectionHeader& h)
{
    if (!h.currentNext) return;
    auto pat = parsePatSection(section);
    if (!pat) return;

    auto& pend = pendingPat_;
    if (pend.version != h.version || pend.tsid != pat->transportStreamId ||
        pend.lastSection != h.lastSectionNumber) {
        pend = {};
        pend.version = h.version;
        pend.tsid = pat->transportStreamId;
        pend.lastSection = h.lastSectionNumber;
    }
    pend.sections[h.sectionNumber] = std::move(pat->entries);

    const bool complete = pend.sections.size() == pend.lastSection + 1u;
    if (complete && (patVersion_ != pend.version || tsid_ != pend.tsid)) commitPat();
}

void Analyzer::commitPat()
{
    patVersion_ = pendingPat_.version;
    tsid_ = pendingPat_.tsid;
    networkPid_.reset();

    std::map<std::uint16_t, ProgramInfo> next;
    for (const auto& [num, entries] : pendingPat_.sections) {
        for (const PatEntry& e : entries) {
            if (e.programNumber == 0) {
                networkPid_ = e.pid;
                continue;
            }
            ProgramInfo pi{e.programNumber, e.pid, std::nullopt};
            if (auto old = programs_.find(e.programNumber); old != programs_.end() && old->second.pmtPid == e.pid)
                pi.pmt = old->second.pmt;
            next[e.programNumber] = std::move(pi);
        }
    }
    programs_ = std::move(next);
    ++psiVersion_;

    coreLog()->info("PAT v{}: TS id {}, {} program(s){}", *patVersion_, *tsid_, programs_.size(),
                    networkPid_ ? std::format(", network PID {:#06x}", *networkPid_) : std::string());
    for (const auto& [num, prog] : programs_)
        coreLog()->debug("  program {} -> PMT PID {:#06x}", num, prog.pmtPid);

    std::map<Pid, Time> deadlines;
    for (const auto& [num, prog] : programs_) {
        auto old = pmtDeadlines_.find(prog.pmtPid);
        deadlines[prog.pmtPid] = old != pmtDeadlines_.end() ? old->second : now_ + options_.pmtInterval;
    }
    pmtDeadlines_ = std::move(deadlines);
    rebuildPidDeadlines();
}

void Analyzer::handlePmt(Pid pid, std::span<const std::uint8_t> section)
{
    auto pmt = parsePmtSection(section);
    if (!pmt) return;
    auto it = programs_.find(pmt->programNumber);
    if (it == programs_.end() || it->second.pmtPid != pid) return;
    if (it->second.pmt && it->second.pmt->version == pmt->version) return;
    const Pmt& stored = *(it->second.pmt = std::move(*pmt));
    ++psiVersion_;
    coreLog()->info("PMT v{} for program {} (PID {:#06x}): PCR PID {:#06x}, {} stream(s)", stored.version,
                    stored.programNumber, pid, stored.pcrPid, stored.streams.size());
    for (const auto& es : stored.streams)
        coreLog()->debug("  PID {:#06x}  type {:#04x}  {}", es.pid, es.streamType, streamTypeName(es.streamType));
    rebuildPidDeadlines();
}

// 1.6 watches every PID the PMTs refer to (elementary streams and PCR PIDs).
void Analyzer::rebuildPidDeadlines()
{
    std::map<Pid, Time> next;
    auto add = [&](Pid pid) {
        if (pid == kNullPid) return;
        auto old = pidDeadlines_.find(pid);
        next[pid] = old != pidDeadlines_.end() ? old->second : now_ + options_.pidTimeout;
    };
    for (const auto& [num, prog] : programs_) {
        if (!prog.pmt) continue;
        add(prog.pmt->pcrPid);
        for (const auto& es : prog.pmt->streams) add(es.pid);
    }
    pidDeadlines_ = std::move(next);

    // Priority 2: PCR PIDs (2.3, 2.4) and video/audio PIDs (2.5). Keep the state of
    // PIDs still referenced.
    std::map<Pid, PcrState> pcr;
    std::map<Pid, std::uint8_t> es;
    for (const auto& [num, prog] : programs_) {
        if (!prog.pmt) continue;
        if (prog.pmt->pcrPid != kNullPid) {
            auto old = pcr_.find(prog.pmt->pcrPid);
            pcr[prog.pmt->pcrPid] = old != pcr_.end() ? std::move(old->second) : PcrState{};
        }
        for (const auto& s : prog.pmt->streams)
            if (isVideoStreamType(s.streamType) || isAudioStreamType(s.streamType)) es[s.pid] = s.streamType;
    }
    pcr_ = std::move(pcr);
    esTypes_ = std::move(es);
    std::erase_if(ptsDeadlines_, [this](const auto& kv) { return !esTypes_.contains(kv.first); });
}

// ---------------------------------------------------------------------------
// PCR (2.3a, 2.3b, 2.4) and PTS (2.5)
// ---------------------------------------------------------------------------

void Analyzer::checkPcr(const TsPacket& p, PidStats& stats)
{
    PcrState& st = pcr_[p.pid];
    const std::uint64_t pcr = *p.af.pcr;
    const std::uint64_t packet = totalPackets_;
    auto restart = [&] {
        st.last = pcr;
        st.lastPacket = packet;
        st.unwrapped = pcr;
        st.originPacket = packet;
        st.originTicks = pcr;
        st.window.clear();
        st.window.push_back({0.0, 0.0});
    };
    if (!st.last || p.af.discontinuity) { // a flagged discontinuity: any jump is allowed
        restart();
        return;
    }

    constexpr std::uint64_t kWrap = PcrClock::kPcrWrap;
    const std::uint64_t forward = (pcr + kWrap - *st.last) % kWrap;
    const bool backwards = forward > kWrap / 2;
    const double deltaNs = backwards ? -static_cast<double>(kWrap - forward) * 1000.0 / 27.0
                                     : static_cast<double>(forward) * 1000.0 / 27.0;

    if (backwards || deltaNs > toNs(options_.pcrDiscontinuity)) { // 2.3b
        raise(Indicator::PcrDiscontinuityError, p.pid,
              std::format("PCR {} {:.1f} ms without discontinuity_indicator", backwards ? "went back" : "jumped",
                          std::abs(deltaNs) / 1e6));
        restart();
        return;
    }
    const Time interval{static_cast<std::int64_t>(deltaNs)};
    stats.pcrIntervalMax = std::max(stats.pcrIntervalMax, interval);
    if (interval > options_.pcrRepetition) // 2.3a
        raise(Indicator::PcrRepetitionError, p.pid,
              std::format("PCR interval {:.1f} ms (limit {} ms)", deltaNs / 1e6, toMs(options_.pcrRepetition)));

    st.last = pcr;
    st.lastPacket = packet;
    st.unwrapped += forward;
    st.window.push_back(
        {static_cast<double>(packet - st.originPacket), static_cast<double>(st.unwrapped - st.originTicks)});
    checkPcrAccuracy(p.pid, st, stats);
}

// 2.4: a PCR should be within +-500 ns of the time its position in a constant-rate
// stream implies. The rate comes from a least-squares fit of PCR against packet
// position over the last second; the newest PCR's distance from the line is its
// error. Only meaningful for constant bitrate: if the rate between consecutive PCRs
// strays from the fit by more than 2%, the stream is variable-bitrate and the PCR
// isn't judged.
void Analyzer::checkPcrAccuracy(Pid pid, PcrState& st, PidStats& stats)
{
    auto& w = st.window;
    while (w.size() > 2 && w.back().ticks - w.front().ticks > kAccuracyWindowTicks) w.pop_front();
    if (w.size() < kAccuracyMinPcrs) return;

    double mx = 0, my = 0;
    for (const auto& pt : w) {
        mx += pt.packet;
        my += pt.ticks;
    }
    mx /= static_cast<double>(w.size());
    my /= static_cast<double>(w.size());
    double sxx = 0, sxy = 0;
    for (const auto& pt : w) {
        sxx += (pt.packet - mx) * (pt.packet - mx);
        sxy += (pt.packet - mx) * (pt.ticks - my);
    }
    if (sxx <= 0) return;
    const double ticksPerPacket = sxy / sxx;

    bool constantRate = ticksPerPacket > 0;
    for (std::size_t i = 1; i < w.size() && constantRate; ++i) {
        const double dp = w[i].packet - w[i - 1].packet;
        if (dp <= 0) continue;
        const double rate = (w[i].ticks - w[i - 1].ticks) / dp;
        if (std::abs(rate / ticksPerPacket - 1.0) > kConstantRateTolerance) constantRate = false;
    }
    stats.pcrConstantRate = constantRate;
    if (!constantRate) return;

    const auto& last = w.back();
    const double errorNs = (last.ticks - (my + ticksPerPacket * (last.packet - mx))) * 1000.0 / 27.0;
    stats.pcrAccuracyNs = std::max(stats.pcrAccuracyNs.value_or(0.0), std::abs(errorNs));
    if (std::abs(errorNs) > toNs(options_.pcrAccuracy))
        raise(Indicator::PcrAccuracyError, pid,
              std::format("PCR off by {:+.0f} ns (limit +-{:.0f} ns)", errorNs, toNs(options_.pcrAccuracy)));
}

// 2.5: video and audio PIDs need a PTS at least every 700 ms. Timed from the PID's
// first PES start, so a PID that never appears is left to 1.6 PID_error.
void Analyzer::checkPes(const TsPacket& p)
{
    const auto d = p.payload;
    if (d.size() < 9 || d[0] != 0x00 || d[1] != 0x00 || d[2] != 0x01) return;
    switch (d[3]) { // stream_ids without the optional PES header
    case 0xBC: case 0xBE: case 0xBF: case 0xF0: case 0xF1: case 0xF2: case 0xF8: case 0xFF: return;
    default: break;
    }
    const bool hasPts = (d[7] & 0x80) != 0;
    if (!hasPts) {
        ptsDeadlines_.try_emplace(p.pid, now_ + options_.ptsInterval);
        return;
    }
    ptsDeadlines_[p.pid] = now_ + options_.ptsInterval;
    if (!alarms_.empty()) clearCondition(Indicator::PtsError, p.pid);
}

// ---------------------------------------------------------------------------
// Timers and bitrate
// ---------------------------------------------------------------------------

void Analyzer::checkTimers()
{
    if (now_ > patDeadline_) {
        raise(Indicator::PatError, kPatPid,
              std::format("no PAT for more than {} ms", toMs(options_.patInterval)), ErrorKind::Condition);
        patDeadline_ = now_ + options_.patInterval;
    }
    for (auto& [pid, deadline] : pmtDeadlines_) {
        if (now_ > deadline) {
            raise(Indicator::PmtError, pid, std::format("no PMT for more than {} ms", toMs(options_.pmtInterval)),
                  ErrorKind::Condition);
            deadline = now_ + options_.pmtInterval;
        }
    }
    for (auto& [pid, deadline] : pidDeadlines_) {
        if (now_ > deadline) {
            raise(Indicator::PidError, pid,
                  std::format("referenced PID absent for more than {} ms", toMs(options_.pidTimeout)),
                  ErrorKind::Condition);
            deadline = now_ + options_.pidTimeout;
        }
    }
    for (auto& [pid, deadline] : ptsDeadlines_) {
        // Only while the PID is flowing (seen in the last half interval): a PID that
        // stopped altogether is 1.6's job.
        const auto seen = pidStats_.find(pid);
        const bool flowing = seen != pidStats_.end() && now_ - seen->second.lastSeen < options_.ptsInterval / 2;
        if (now_ > deadline && !flowing) deadline = now_ + options_.ptsInterval;
        if (now_ > deadline) {
            raise(Indicator::PtsError, pid, std::format("no PTS for more than {} ms", toMs(options_.ptsInterval)),
                  ErrorKind::Condition);
            deadline = now_ + options_.ptsInterval;
        }
    }
    expireAlarms();
}

void Analyzer::updateBitrates()
{
    const double seconds = std::chrono::duration<double>(now_ - windowStart_).count();
    constexpr double kBitsPerPacket = kTsPacketSize * 8.0;
    totalBitrate_ = static_cast<double>(windowPackets_) * kBitsPerPacket / seconds;
    for (auto& [pid, st] : pidState_) {
        pidStats_[pid].bitrate = static_cast<double>(st.windowPackets) * kBitsPerPacket / seconds;
        st.windowPackets = 0;
    }
    windowPackets_ = 0;
    windowStart_ = now_;
}

// ---------------------------------------------------------------------------
// Errors and alarms
// ---------------------------------------------------------------------------

void Analyzer::raise(Indicator i, std::optional<Pid> pid, std::string detail, ErrorKind kind)
{
    auto& s = indicators_[static_cast<std::size_t>(i)];
    ++s.count;
    s.lastTime = now_;

    const AlarmKey key = alarmKey(i, pid);
    auto [it, raised] = alarms_.try_emplace(key);
    AlarmState& alarm = it->second;
    if (raised) {
        alarm.raisedAt = now_;
        alarm.detail = detail;
    }
    alarm.lastError = now_;
    ++alarm.errors;
    if (kind == ErrorKind::Condition)
        alarm.conditionActive = true;
    else
        alarm.lastEventError = now_;

    if (raised) emitAlarm(AlarmTransition::Raised, key, alarm);

    events_.push_back({now_, i, pid, std::move(detail)});
    if (onError_) onError_(events_.back());
    while (events_.size() > options_.maxEvents) events_.pop_front();
}

// The condition behind an alarm has ended (PAT arrived, sync regained, ...). The
// alarm clears now unless a one-off error on the same key is still within its hold time.
void Analyzer::clearCondition(Indicator i, std::optional<Pid> pid)
{
    auto it = alarms_.find(alarmKey(i, pid));
    if (it == alarms_.end()) return;
    AlarmState& alarm = it->second;
    alarm.conditionActive = false;
    if (!alarm.lastEventError || now_ - *alarm.lastEventError >= options_.alarmClearDelay) {
        emitAlarm(AlarmTransition::Cleared, it->first, alarm);
        alarms_.erase(it);
    }
}

void Analyzer::expireAlarms()
{
    for (auto it = alarms_.begin(); it != alarms_.end();) {
        const AlarmState& alarm = it->second;
        if (!alarm.conditionActive && alarm.lastEventError &&
            now_ - *alarm.lastEventError >= options_.alarmClearDelay) {
            emitAlarm(AlarmTransition::Cleared, it->first, alarm);
            it = alarms_.erase(it);
        } else {
            ++it;
        }
    }
}

void Analyzer::emitAlarm(AlarmTransition t, const AlarmKey& key, const AlarmState& st)
{
    if (!onAlarm_) return;
    AlarmEvent ev;
    ev.transition = t;
    ev.indicator = key.first;
    if (key.second >= 0) ev.pid = static_cast<Pid>(key.second);
    ev.time = now_;
    ev.raisedAt = st.raisedAt;
    ev.lastError = st.lastError;
    ev.errors = st.errors;
    ev.detail = st.detail;
    onAlarm_(ev);
}

std::vector<ActiveAlarm> Analyzer::activeAlarms() const
{
    std::vector<ActiveAlarm> out;
    out.reserve(alarms_.size());
    for (const auto& [key, st] : alarms_) {
        ActiveAlarm a;
        a.indicator = key.first;
        if (key.second >= 0) a.pid = static_cast<Pid>(key.second);
        a.raisedAt = st.raisedAt;
        a.lastError = st.lastError;
        a.errors = st.errors;
        a.detail = st.detail;
        out.push_back(std::move(a));
    }
    return out;
}

} // namespace vid::core

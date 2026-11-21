#include "core/analyzer.h"

#include "core/log.h"

#include <format>

namespace vid::core {

namespace {
constexpr Time kTimerResolution = 10ms;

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
    if (p.transportError) ++stats.transportErrors;
    if (p.scrambling) ++stats.scrambledPackets;
    if (p.af.pcr) ++stats.pcrCount;
    if (p.malformed) ++stats.malformed;

    const CcResult cc = checkContinuity(p, st, stats);

    const bool pmtPid = isPmtPid(p.pid);
    if (p.scrambling) {
        if (p.pid == kPatPid)
            raise(Indicator::PatError, p.pid, "PID 0x0000 is scrambled");
        else if (pmtPid)
            raise(Indicator::PmtError, p.pid, "PMT PID is scrambled");
    }

    if (auto d = pidDeadlines_.find(p.pid); d != pidDeadlines_.end()) {
        d->second = now_ + options_.pidTimeout;
        if (!alarms_.empty()) clearCondition(Indicator::PidError, p.pid);
    }

    if ((p.pid == kPatPid || pmtPid) && cc != CcResult::Duplicate && !p.malformed &&
        p.scrambling == 0 && !p.transportError) {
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

void Analyzer::onSection(Pid pid, std::span<const std::uint8_t> section)
{
    const auto h = parseSectionHeader(section);
    if (!h) return;
    if (h->syntaxIndicator && !sectionCrcValid(section)) {
        ++pidStats_[pid].crcErrors; // counted for 2.2 CRC_error later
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

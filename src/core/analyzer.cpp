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

constexpr Time kUnreferencedGone = 5s; // 3.4a: an unreferenced PID absent this long has gone

// 3.2: longest allowed gap between repeats of one section (ETSI TS 101 211). EIT
// schedule uses the most lenient value (later days may be sent less often).
std::optional<Time> siMaxInterval(std::uint8_t tableId)
{
    if (tableId == 0x40 || tableId == 0x41 || tableId == 0x4A) return 10s; // NIT, BAT
    if (tableId == 0x42 || tableId == 0x4E) return 2s;                     // SDT, EIT p/f actual
    if (tableId == 0x46 || tableId == 0x4F) return 10s;                    // SDT, EIT p/f other
    if (tableId >= 0x50 && tableId <= 0x6F) return 30s;                    // EIT schedule
    if (tableId == 0x70 || tableId == 0x73) return 30s;                    // TDT, TOT
    return std::nullopt;
}

// CA_PIDs (ECM/EMM) in a descriptor loop: CA_descriptor (tag 0x09).
void collectCaPids(std::span<const std::uint8_t> d, std::vector<Pid>& out)
{
    for (std::size_t i = 0; i + 2 <= d.size();) {
        const std::uint8_t tag = d[i];
        const std::size_t len = d[i + 1];
        if (i + 2 + len > d.size()) break;
        if (tag == 0x09 && len >= 4) out.push_back(static_cast<Pid>(((d[i + 4] & 0x1F) << 8) | d[i + 5]));
        i += 2 + len;
    }
}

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
    for (auto& [pid, st] : pes_) { // bytes were lost: PES lengths and order can't be judged
        st.active = false;
        st.lastDts.reset();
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

    // A packet with transport_error_indicator set has an untrustworthy header: its
    // PID, CC and adaptation field may be garbage (in a damaged satellite capture
    // they scatter over thousands of PIDs that don't exist, and a fake PCR among
    // them would capture the stream clock). It counts for 2.1 and the TS rate only.
    const bool trusted = !p.transportError;

    switch (options_.clock) {
    case ClockSource::Pcr:
        clockNsPerPacket_ = pcrClock_.nsPerPacket();
        now_ = pcrClock_.onPacket(p.pid, p.malformed || !trusted ? std::nullopt : p.af.pcr,
                                  trusted && p.af.discontinuity);
        break;
    case ClockSource::Arrival: now_ = arrival_; break;
    case ClockSource::PacketRate:
        now_ = options_.packetRate > 0
                   ? Time{static_cast<std::int64_t>(static_cast<double>(totalPackets_ - 1) * 1e9 / options_.packetRate)}
                   : Time{0};
        break;
    }
    if (!clockLogged_ && options_.clock == ClockSource::Pcr && pcrClock_.pid()) {
        clockLogged_ = true;
        coreLog()->debug("Stream clock follows PCR on PID {:#06x}", *pcrClock_.pid());
        // Packets before the first PCR have no time (all at 0): leave them out of the
        // first bitrate window, which they would inflate.
        windowPackets_ = 0;
        for (auto& [pid, st] : pidState_) st.windowPackets = 0;
        windowStart_ = now_;
    }
    if (!started_) {
        started_ = true;
        startTime_ = now_;
        windowStart_ = now_;
        patDeadline_ = now_ + options_.patInterval;
        nextTimerCheck_ = now_;
        nitActualDeadline_ = now_ + options_.nitInterval;
        sdtActualDeadline_ = now_ + options_.sdtActualInterval;
        eitActualDeadline_ = now_ + options_.eitActualInterval;
        tdtDeadline_ = now_ + options_.tdtInterval;
        rebuildReferenced();
    }

    if (onPacket_) onPacket_(raw.first(kTsPacketSize), p.pid, now_);

    if (!trusted) { // 2.1
        ++transportErrorPackets_;
        ++windowPackets_;
        // Name the PID only if good packets have been seen on it; otherwise the
        // error belongs to the stream.
        std::optional<Pid> pid;
        if (auto s = pidStats_.find(p.pid); s != pidStats_.end()) {
            ++s->second.transportErrors;
            pid = p.pid;
        }
        raise(Indicator::TransportError, pid, "transport_error_indicator set");
        tick();
        return;
    }

    if (p.pid == kNullPid) lastNullPacket_ = totalPackets_; // stuffing: the stream is held at a constant rate (2.4)

    // 3.4a: a PID the PAT/PMTs/CAT don't refer to (0x0000-0x001F are reserved for PSI/SI).
    if (options_.priority3 != Priority3Mode::Off && p.pid >= 0x0020 && p.pid != kNullPid && p.pid != 0x1FFB &&
        !referenced_[p.pid])
        unreferenced_.try_emplace(p.pid, now_ + options_.unreferencedTimeout);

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

    const CcResult cc = checkContinuity(p, st, stats);
    if (cc != CcResult::Duplicate && p.hasPayload() && !p.malformed)
        if (auto pes = pes_.find(p.pid); pes != pes_.end()) checkPesStructure(p, pes->second, cc == CcResult::Error);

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

    if (isSectionPid(p.pid) && cc != CcResult::Duplicate && !p.malformed && p.scrambling == 0) {
        const Pid pid = p.pid;
        st.sections.push(p, [this, pid](std::span<const std::uint8_t> s) { onSection(pid, s); });
    }

    tick();
}

void Analyzer::tick()
{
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

// 2.2 covers the CAT, PAT, PMT, NIT, EIT, BAT, SDT and TOT. ATSC PSIP (0x1FFB) and the
// ISDB BIT (0x0024) are read only to tell the SI standard.
constexpr Pid kAtscPsipPid = 0x1FFB;
constexpr Pid kIsdbBitPid = 0x0024;

bool Analyzer::isSectionPid(Pid pid) const
{
    return pid == kPatPid || pid == kCatPid || isPmtPid(pid) || pid == 0x0010 || pid == 0x0011 || pid == 0x0012 ||
           pid == 0x0013 || pid == 0x0014 || pid == kAtscPsipPid || pid == kIsdbBitPid ||
           (networkPid_ && pid == *networkPid_) || intPids_.contains(pid) || cuePids_.contains(pid);
}

void Analyzer::noteStandard(Pid pid, std::uint8_t tid)
{
    auto& e = evidence_;
    if (pid == nitPid() && (tid == 0x40 || tid == 0x41)) e.nit = true;
    else if (pid == 0x0011 && (tid == 0x42 || tid == 0x46)) e.sdt = true;
    else if (pid == 0x0012 && tid >= 0x4E && tid <= 0x6F) e.eit = true;
    else if (pid == 0x0013 && tid == 0x71) e.rst = true;
    else if (pid == 0x0014 && (tid == 0x70 || tid == 0x73)) e.time = true;
    else if (pid == kAtscPsipPid && tid >= 0xC7 && tid <= 0xCD) e.psip = true; // MGT, VCT, RRT, EIT, ETT, STT
    else if (pid == kIsdbBitPid && tid == 0xC4) e.bit = true;
    if (!e.dvbTablesSince && (e.nit || e.eit || e.time)) e.dvbTablesSince = now_;
}

SiStandard Analyzer::siStandard() const
{
    const auto& e = evidence_;
    if (e.psip || e.ga94) return SiStandard::Atsc;
    if (e.bit || e.isdbNit) return SiStandard::Isdb;
    if (e.rst) return SiStandard::Dvb;
    if (e.dvbTablesSince)
        return e.dvbConfirmed || inputEnded_ || now_ - *e.dvbTablesSince >= options_.isdbGrace ? SiStandard::Dvb
                                                                                              : SiStandard::Unknown;
    if (inputEnded_ || (started_ && now_ - startTime_ >= options_.standardDecideAfter)) return SiStandard::None;
    return SiStandard::Unknown;
}

void Analyzer::endOfInput()
{
    inputEnded_ = true;
    logStandard();
}

void Analyzer::logStandard()
{
    const SiStandard s = siStandard();
    if (s == loggedStandard_) return;
    loggedStandard_ = s;
    if (s == SiStandard::Dvb) evidence_.dvbConfirmed = true; // stays DVB while held errors replay at their times
    if (s != SiStandard::Unknown && !held_.empty()) {
        // Settled: Priority 3 errors held while it might have been ISDB are reported
        // (at their own times) if it is DVB, else dropped.
        auto held = std::move(held_);
        held_.clear();
        if (priority3Active()) {
            const Time now = now_;
            for (auto& h : held) {
                now_ = h.time;
                if (h.raise)
                    raise(h.indicator, h.pid, std::move(h.detail), h.kind);
                else
                    clearCondition(h.indicator, h.pid);
            }
            now_ = now;
        }
    }
    coreLog()->info("SI standard: {} ({}) at {:.3f} s{}", siStandardName(s), siStandardEvidence(),
                    std::chrono::duration<double>(now_).count(),
                    options_.priority3 != Priority3Mode::Auto ? ""
                    : s == SiStandard::Dvb                    ? "; checking Priority 3"
                                                              : "; not checking Priority 3");
}

std::string Analyzer::siStandardEvidence() const
{
    const auto& e = evidence_;
    std::vector<const char*> parts;
    switch (siStandard()) {
    case SiStandard::Atsc:
        if (e.psip) parts.push_back("PSIP on PID 0x1FFB");
        if (e.ga94) parts.push_back("GA94 registration in a PMT");
        break;
    case SiStandard::Isdb:
        if (e.bit) parts.push_back("BIT on PID 0x0024");
        if (e.isdbNit) parts.push_back("ISDB descriptors in the NIT");
        break;
    case SiStandard::Dvb:
        if (e.nit) parts.push_back("NIT");
        if (e.sdt) parts.push_back("SDT");
        if (e.eit) parts.push_back("EIT");
        if (e.rst) parts.push_back("RST");
        if (e.time) parts.push_back("TDT/TOT");
        break;
    case SiStandard::None:
    case SiStandard::Unknown:
        parts.push_back(e.sdt ? "SDT only" : "no SI tables");
        break;
    }
    std::string s;
    for (const char* p : parts) s += (s.empty() ? "" : ", ") + std::string(p);
    return s;
}

bool Analyzer::priority3Active() const
{
    switch (options_.priority3) {
    case Priority3Mode::On: return true;
    case Priority3Mode::Off: return false;
    case Priority3Mode::Auto: break;
    }
    return siStandard() == SiStandard::Dvb;
}

bool Analyzer::priority3Tentative() const
{
    return options_.priority3 == Priority3Mode::Auto && evidence_.dvbTablesSince &&
           siStandard() == SiStandard::Unknown;
}

const char* priority3ModeName(Priority3Mode m)
{
    switch (m) {
    case Priority3Mode::On: return "on";
    case Priority3Mode::Off: return "off";
    case Priority3Mode::Auto: break;
    }
    return "auto";
}

void Analyzer::onSection(Pid pid, std::span<const std::uint8_t> section)
{
    const auto h = parseSectionHeader(section);
    if (!h) return;
    // Long-form sections carry a CRC_32; so does the TOT (table_id 0x73), though it's
    // short-form. The TDT (0x70) has none, nor does the stuffing table (0x72), whose
    // bytes are arbitrary even when section_syntax_indicator is set.
    // SCTE 35's splice_info_section (0xFC) is short-form but has one too.
    const bool cue = cuePids_.contains(pid);
    const bool hasCrc = h->tableId != 0x72 && (h->syntaxIndicator || h->tableId == 0x73 || (cue && h->tableId == 0xFC));
    const bool foreign = pid == kAtscPsipPid || pid == kIsdbBitPid; // read only to tell the standard
    if (hasCrc && !sectionCrcValid(section)) { // the section is not used
        ++pidStats_[pid].crcErrors;
        if (!intPids_.contains(pid) && !foreign && !cue) // 2.2 covers PSI/SI tables, not the INT, PSIP or SCTE 35
            raise(Indicator::CrcError, pid, std::format("CRC error in a section with table_id 0x{:02X}", h->tableId));
        return;
    }
    noteStandard(pid, h->tableId);
    if (foreign) return;

    if (cue) {
        if (h->tableId == 0xFC) handleCue(pid, section);
        return;
    }

    // IP/MAC Notification Table (EN 301 192) on a PID the PMTs mark as INT.
    if (intPids_.contains(pid)) {
        if (h->tableId == 0x4C && h->currentNext)
            if (auto t = parseIntSection(section)) {
                t->pid = pid;
                auto& slot = intSections_[{pid, t->platformId, t->sectionNumber}];
                if (slot.entries.empty() || slot.version != t->version)
                    coreLog()->debug("INT on PID {:#06x}: platform {:#08x} \"{}\", v{}, {} entries", pid, t->platformId,
                                     t->platformName, t->version, t->entries.size());
                slot = std::move(*t);
            }
        return;
    }

    // Network name and delivery systems from the NIT actual.
    if (pid == nitPid() && h->tableId == 0x40 && h->currentNext) {
        if (auto nit = parseNitSection(section)) {
            if (nit->isdbDescriptors) evidence_.isdbNit = true;
            if (!network_ || network_->networkId != nit->networkId || network_->version != nit->version) {
                network_ = NetworkInfo{nit->networkId, nit->version, {}, {}};
                coreLog()->debug("NIT v{}: network {} \"{}\"", nit->version, nit->networkId, nit->name);
            }
            if (!nit->name.empty()) network_->name = nit->name;
            for (auto& ts : nit->transportStreams) network_->transportStreams[ts.transportStreamId] = std::move(ts);
        }
    }

    if (pid == kCatPid) { // 2.6
        if (h->tableId != 0x01) {
            raise(Indicator::CatError, pid, std::format("table_id 0x{:02X} on PID 0x0001", h->tableId));
        } else {
            catSeen_ = true;
            clearCondition(Indicator::CatError, kCatPid);
            // EMM PIDs (3.4a)
            std::vector<Pid> emm;
            if (h->syntaxIndicator && section.size() >= 12)
                collectCaPids(section.subspan(8, section.size() - 12), emm);
            if (emm != catEmmPids_) {
                catEmmPids_ = std::move(emm);
                rebuildReferenced();
            }
        }
        return;
    }

    // Service names from the SDT actual (for the report, whatever Priority 3 says).
    if (pid == 0x0011 && h->tableId == 0x42 && h->currentNext) {
        if (auto sdt = parseSdtSection(section); sdt && (!tsid_ || sdt->transportStreamId == *tsid_)) {
            for (auto& svc : sdt->services) {
                auto& slot = services_[svc.serviceId];
                if (slot.name != svc.name || slot.provider != svc.provider || slot.serviceType != svc.serviceType ||
                    slot.eitPresentFollowing != svc.eitPresentFollowing || slot.eitSchedule != svc.eitSchedule) {
                    if (slot.name.empty() && !svc.name.empty())
                        coreLog()->debug("Service {}: \"{}\" ({}), provider \"{}\"", svc.serviceId, svc.name,
                                         svc.serviceType ? serviceTypeName(*svc.serviceType) : "?", svc.provider);
                    slot = std::move(svc);
                }
            }
        }
    }

    // Priority 3: DVB SI (NIT, SDT/BAT, EIT, RST, TDT/TOT). In Auto the bookkeeping runs
    // before the stream is known to be DVB (its errors aren't reported until then), so
    // tables seen meanwhile aren't later reported missing.
    if (pid != kPatPid && !isPmtPid(pid)) {
        if (options_.priority3 != Priority3Mode::Off) checkSi(pid, *h);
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
    // ATSC: a registration_descriptor (tag 0x05) with format_identifier "GA94".
    auto ga94 = [](std::span<const std::uint8_t> d) {
        for (std::size_t i = 0; i + 2 <= d.size();) {
            const std::size_t len = d[i + 1];
            if (i + 2 + len > d.size()) break;
            if (d[i] == 0x05 && len >= 4 && d[i + 2] == 'G' && d[i + 3] == 'A' && d[i + 4] == '9' && d[i + 5] == '4')
                return true;
            i += 2 + len;
        }
        return false;
    };
    if (ga94(stored.programDescriptors) ||
        std::any_of(stored.streams.begin(), stored.streams.end(), [&](const auto& s) { return ga94(s.descriptors); }))
        evidence_.ga94 = true;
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
            if (isVideoStreamType(s.streamType) || isAudioStream(s)) es[s.pid] = s.streamType;
    }
    pcr_ = std::move(pcr);
    esTypes_ = std::move(es);
    // PES checks: video, audio, PES private data (0x06) and metadata PES (0x15).
    std::map<Pid, PesState> pes;
    for (const auto& [num, prog] : programs_) {
        if (!prog.pmt) continue;
        for (const auto& s : prog.pmt->streams) {
            const bool media = isVideoStreamType(s.streamType) || isAudioStream(s);
            if (!media && s.streamType != 0x06 && s.streamType != 0x15) continue;
            auto old = pes_.find(s.pid);
            PesState& st = pes[s.pid] = old != pes_.end() ? old->second : PesState{};
            st.orderChecked = st.orderChecked || media;
        }
    }
    pes_ = std::move(pes);
    // INT PIDs: private sections with data_broadcast_id 0x000B (IP/MAC notification).
    std::set<Pid> ints;
    for (const auto& [num, prog] : programs_)
        if (prog.pmt)
            for (const auto& s : prog.pmt->streams)
                if (findDataBroadcastId(s.descriptors) == std::uint16_t{0x000B}) ints.insert(s.pid);
    // SCTE 35 cue PIDs (stream_type 0x86), with their program's PCR PID for the pre-roll.
    cuePids_.clear();
    for (const auto& [num, prog] : programs_)
        if (prog.pmt)
            for (const auto& s : prog.pmt->streams)
                if (s.streamType == 0x86) cuePids_.emplace(s.pid, prog.pmt->pcrPid);
    if (ints != intPids_) {
        intPids_ = std::move(ints);
        std::erase_if(intSections_, [this](const auto& kv) { return !intPids_.contains(std::get<0>(kv.first)); });
    }
    std::erase_if(ptsDeadlines_, [this](const auto& kv) { return !esTypes_.contains(kv.first); });
    rebuildReferenced();
}

void Analyzer::handleCue(Pid pid, std::span<const std::uint8_t> section)
{
    CueEvent e;
    e.time = now_;
    e.pid = pid;
    std::string why;
    e.info = parseSpliceInfo(section, &why);
    e.summary = e.info ? describeSplice(*e.info) : "malformed: " + why;
    if (e.info && e.info->spliceTime) {
        const auto pcr = pcr_.find(cuePids_.at(pid));
        if (pcr != pcr_.end() && pcr->second.last) {
            constexpr std::int64_t kWrap = std::int64_t{1} << 33;
            std::int64_t d = (*e.info->spliceTime - static_cast<std::int64_t>(*pcr->second.last / 300)) % kWrap;
            if (d > kWrap / 2) d -= kWrap;
            if (d < -kWrap / 2) d += kWrap;
            if (d > -90'000LL * 600 && d < 90'000LL * 600) e.preRoll = static_cast<double>(d) / 90'000.0;
        }
    }
    ++cueCount_;
    if (e.info && e.info->commandType != 0x00) // splice_null is a heartbeat
        coreLog()->debug("SCTE 35 on PID {:#06x}: {}", pid, e.summary);
    cues_.push_back(std::move(e));
    while (cues_.size() > kMaxCues) cues_.pop_front();
    if (onCue_) onCue_(cues_.back());
}

// ---------------------------------------------------------------------------
// Priority 3: DVB SI (3.1, 3.2, 3.4a, 3.5, 3.6, 3.7, 3.8)
// ---------------------------------------------------------------------------

std::vector<IpMacTable> Analyzer::ipMacTables() const
{
    std::vector<IpMacTable> out;
    for (const auto& [key, section] : intSections_) {
        if (out.empty() || out.back().pid != section.pid || out.back().platformId != section.platformId) {
            out.push_back(section);
        } else {
            auto& t = out.back();
            t.entries.insert(t.entries.end(), section.entries.begin(), section.entries.end());
            t.lastSectionNumber = std::max(t.lastSectionNumber, section.lastSectionNumber);
        }
    }
    return out;
}

bool Analyzer::psiComplete() const
{
    if (!patVersion_) return false;
    return std::all_of(programs_.begin(), programs_.end(), [](const auto& kv) { return kv.second.pmt.has_value(); });
}

// 3.4a: the PIDs the PAT, PMTs (streams, PCR, ECMs) and CAT (EMMs) refer to.
void Analyzer::rebuildReferenced()
{
    referenced_.reset();
    referenced_.set(kPatPid);
    referenced_.set(kCatPid);
    referenced_.set(nitPid());
    std::vector<Pid> ca = catEmmPids_;
    for (const auto& [num, prog] : programs_) {
        referenced_.set(prog.pmtPid);
        if (!prog.pmt) continue;
        if (prog.pmt->pcrPid != kNullPid) referenced_.set(prog.pmt->pcrPid);
        collectCaPids(prog.pmt->programDescriptors, ca);
        for (const auto& es : prog.pmt->streams) {
            referenced_.set(es.pid);
            collectCaPids(es.descriptors, ca);
        }
    }
    for (Pid pid : ca) referenced_.set(pid & 0x1FFF);
    for (auto it = unreferenced_.begin(); it != unreferenced_.end();) {
        if (referenced_[it->first]) {
            clearCondition(Indicator::UnreferencedPid, it->first);
            it = unreferenced_.erase(it);
        } else {
            ++it;
        }
    }
}

void Analyzer::checkSi(Pid pid, const SectionHeader& h)
{
    const std::uint8_t tid = h.tableId;
    if (tid == 0x72) return; // stuffing table: allowed on every SI PID

    // The table-specific indicator, and the table_ids allowed on this PID.
    Indicator ind;
    bool allowed;
    if (pid == nitPid()) {
        ind = tid == 0x41 ? Indicator::NitOtherError : Indicator::NitActualError;
        allowed = tid == 0x40 || tid == 0x41;
    } else if (pid == 0x0011) {
        ind = tid == 0x46 ? Indicator::SdtOtherError : Indicator::SdtActualError;
        allowed = tid == 0x42 || tid == 0x46 || tid == 0x4A; // SDT actual/other, BAT
    } else if (pid == 0x0012) {
        ind = (tid == 0x4F || (tid >= 0x60 && tid <= 0x6F)) ? Indicator::EitOtherError : Indicator::EitActualError;
        allowed = tid >= 0x4E && tid <= 0x6F;
    } else if (pid == 0x0013) {
        ind = Indicator::RstError;
        allowed = tid == 0x71;
    } else if (pid == 0x0014) {
        ind = Indicator::TdtError;
        allowed = tid == 0x70 || tid == 0x73; // TDT, TOT
    } else {
        return;
    }
    if (!allowed) {
        raise(ind, pid, std::format("table_id 0x{:02X} on PID 0x{:04X}", tid, pid));
        return;
    }

    // The table this section belongs to may have its own presence alarm; while that's
    // active, a long gap is already reported there, not again as 3.2.
    std::optional<Indicator> presence;
    switch (tid) {
    case 0x40: presence = Indicator::NitActualError; break;
    case 0x41: presence = Indicator::NitOtherError; break;
    case 0x42: presence = Indicator::SdtActualError; break;
    case 0x46: presence = Indicator::SdtOtherError; break;
    case 0x4E: presence = Indicator::EitActualError; break;
    case 0x4F: presence = Indicator::EitOtherError; break;
    case 0x70: presence = Indicator::TdtError; break;
    default: break;
    }

    // Repetition of this section: no sooner than 25 ms (the table's indicator), no
    // later than the table's maximum (3.2).
    const SiKey key{pid, tid, h.syntaxIndicator ? h.tableIdExtension : std::uint16_t{0},
                    h.syntaxIndicator ? h.sectionNumber : std::uint8_t{0}};
    auto [it, first] = siLastSeen_.try_emplace(key, now_);
    if (!first) {
        const Time gap = now_ - it->second;
        it->second = now_;
        if (gap < options_.siMinInterval) {
            raise(ind, pid,
                  std::format("table_id 0x{:02X} section {} again after {:.1f} ms (min {} ms)", tid, key.section,
                              toNs(gap) / 1e6, toMs(options_.siMinInterval)));
        } else if (const auto max = siMaxInterval(tid); max && gap > *max) {
            const bool absenceReported = presence && alarms_.contains(alarmKey(*presence, pid));
            if (!absenceReported)
                raise(Indicator::SiRepetitionError, pid,
                      std::format("table_id 0x{:02X} section {} after {:.0f} ms (max {} ms)", tid, key.section,
                                  toNs(gap) / 1e6, toMs(*max)));
        }
    }

    // Presence (the table has arrived: its timeout starts over).
    switch (tid) {
    case 0x40:
        nitActualDeadline_ = now_ + options_.nitInterval;
        clearCondition(Indicator::NitActualError, pid);
        break;
    case 0x41:
        nitOtherDeadline_ = now_ + options_.nitInterval;
        clearCondition(Indicator::NitOtherError, pid);
        break;
    case 0x42:
        sdtActualDeadline_ = now_ + options_.sdtActualInterval;
        clearCondition(Indicator::SdtActualError, pid);
        break;
    case 0x46:
        sdtOtherDeadline_ = now_ + options_.sdtOtherInterval;
        clearCondition(Indicator::SdtOtherError, pid);
        break;
    case 0x4E:
        eitActualDeadline_ = now_ + options_.eitActualInterval;
        clearCondition(Indicator::EitActualError, pid);
        checkEitPf(h);
        break;
    case 0x4F:
        eitOtherDeadline_ = now_ + options_.eitOtherInterval;
        clearCondition(Indicator::EitOtherError, pid);
        break;
    case 0x70:
        tdtDeadline_ = now_ + options_.tdtInterval;
        clearCondition(Indicator::TdtError, pid);
        break;
    default: break;
    }
}

// 3.6c: EIT present/following has two sections per service (0 = present, 1 =
// following); both must be there.
void Analyzer::checkEitPf(const SectionHeader& h)
{
    if (!h.syntaxIndicator) return;
    if (h.lastSectionNumber < 1) {
        raise(Indicator::EitPfError, 0x0012,
              std::format("EIT p/f for service {} has last_section_number 0 (needs sections 0 and 1)",
                          h.tableIdExtension));
        return;
    }
    if (h.sectionNumber > 1) return;
    auto [it, first] = eitPf_.try_emplace(h.tableIdExtension);
    EitPf& e = it->second;
    if (first) e.firstSeen = now_;
    e.section[h.sectionNumber] = now_;
    const int other = 1 - h.sectionNumber;
    const bool missing = !e.section[other] || now_ - *e.section[other] > options_.eitActualInterval;
    if (missing && now_ - e.firstSeen > options_.eitActualInterval)
        raise(Indicator::EitPfError, 0x0012,
              std::format("EIT p/f for service {}: no section {} ({}) for more than {} s", h.tableIdExtension, other,
                          other == 0 ? "present" : "following", toMs(options_.eitActualInterval) / 1000));
}

void Analyzer::checkPriority3Timers()
{
    auto timeout = [this](Time& deadline, Time interval, Indicator ind, Pid pid, const char* what) {
        if (now_ <= deadline) return;
        raise(ind, pid, std::format("no {} for more than {} s", what, toMs(interval) / 1000), ErrorKind::Condition);
        deadline = now_ + interval;
    };
    timeout(nitActualDeadline_, options_.nitInterval, Indicator::NitActualError, nitPid(), "NIT_actual (table_id 0x40)");
    timeout(sdtActualDeadline_, options_.sdtActualInterval, Indicator::SdtActualError, 0x0011,
            "SDT_actual (table_id 0x42)");
    // EIT p/f actual is only expected when the SDT announces it (EIT_present_following_flag)
    // for some service; until an SDT arrives, its absence is 3.5a's to report.
    const bool eitPfAnnounced = std::any_of(services_.begin(), services_.end(),
                                            [](const auto& kv) { return kv.second.eitPresentFollowing; });
    if (eitPfAnnounced)
        timeout(eitActualDeadline_, options_.eitActualInterval, Indicator::EitActualError, 0x0012,
                "EIT p/f actual (table_id 0x4E), announced in the SDT");
    else if (now_ > eitActualDeadline_)
        eitActualDeadline_ = now_ + options_.eitActualInterval; // not expected: keep the timer from firing later
    timeout(tdtDeadline_, options_.tdtInterval, Indicator::TdtError, 0x0014, "TDT (table_id 0x70)");
    // The "other" tables are optional: only timed once they've been seen.
    if (nitOtherDeadline_)
        timeout(*nitOtherDeadline_, options_.nitInterval, Indicator::NitOtherError, nitPid(),
                "NIT_other (table_id 0x41)");
    if (sdtOtherDeadline_)
        timeout(*sdtOtherDeadline_, options_.sdtOtherInterval, Indicator::SdtOtherError, 0x0011,
                "SDT_other (table_id 0x46)");
    if (eitOtherDeadline_)
        timeout(*eitOtherDeadline_, options_.eitOtherInterval, Indicator::EitOtherError, 0x0012,
                "EIT p/f other (table_id 0x4F)");

    // 3.4a: judged once the PAT and every PMT are known (until then, everything is
    // unreferenced). Raised once per appearance; cleared when the PID becomes
    // referenced or is gone for 5 s.
    if (!psiComplete()) return;
    for (auto it = unreferenced_.begin(); it != unreferenced_.end();) {
        const Pid pid = it->first;
        const auto seen = pidStats_.find(pid);
        if (seen == pidStats_.end() || now_ - seen->second.lastSeen > kUnreferencedGone) {
            clearCondition(Indicator::UnreferencedPid, pid);
            it = unreferenced_.erase(it);
            continue;
        }
        if (now_ >= it->second && !alarms_.contains(alarmKey(Indicator::UnreferencedPid, pid))) {
            raise(Indicator::UnreferencedPid, pid,
                  std::format("not referenced by the PAT, a PMT or the CAT for more than {} ms",
                              toMs(options_.unreferencedTimeout)),
                  ErrorKind::Condition);
        }
        ++it;
    }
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
        st.lastTime = now_;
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

    // 2.3b is a PCR value that steps away from the time that passed. A forward step
    // over the limit that matches the time since the last PCR is just a late PCR
    // (2.3a): ISDB-T 1-seg services send one every ~200 ms. The time that passed: on
    // the clock's own PID, the packets since the last PCR at the rate before this one;
    // otherwise the stream clock.
    bool late = false;
    if (!backwards && deltaNs > toNs(options_.pcrDiscontinuity)) {
        std::optional<double> elapsedNs;
        if (options_.clock == ClockSource::Pcr && pcrClock_.pid() == p.pid) {
            if (clockNsPerPacket_ > 0.0)
                elapsedNs = static_cast<double>(packet - st.lastPacket) * clockNsPerPacket_;
        } else if (now_ > st.lastTime) {
            elapsedNs = static_cast<double>(toNs(now_ - st.lastTime));
        }
        if (elapsedNs) {
            const double tolerance = std::max(static_cast<double>(toNs(options_.pcrDiscontinuity)), *elapsedNs * 0.1);
            late = std::abs(deltaNs - *elapsedNs) <= tolerance;
        }
    }
    if (backwards || (deltaNs > toNs(options_.pcrDiscontinuity) && !late)) { // 2.3b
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
    st.lastTime = now_;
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
// isn't judged. Nor is it without null packets in the window: a constant-rate
// stream needs stuffing to hold its rate, and a VBR one (ffmpeg's or VLC's default
// output, which has none) can stay within 2% for a second by chance; at 70 ms
// intervals 2% is 1.4 ms, far over the 500 ns limit (VLC over UDP failed 2.4).
void Analyzer::checkPcrAccuracy(Pid pid, PcrState& st, PidStats& stats)
{
    auto& w = st.window;
    while (w.size() > 2 && w.back().ticks - w.front().ticks > kAccuracyWindowTicks) w.pop_front();
    if (w.size() < kAccuracyMinPcrs) return;
    const auto windowStart = st.originPacket + static_cast<std::uint64_t>(w.front().packet);
    if (!lastNullPacket_ || *lastNullPacket_ < windowStart) {
        stats.pcrConstantRate = false;
        return;
    }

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

namespace {
std::uint64_t readPesTimestamp(const std::uint8_t* p)
{
    return (std::uint64_t{(p[0] >> 1) & 0x07u} << 30) | (std::uint64_t{p[1]} << 22) |
           (std::uint64_t{p[2]} >> 1 << 15) | (std::uint64_t{p[3]} << 7) | (p[4] >> 1);
}
// a - b for 33-bit 90 kHz timestamps, across the wrap: in (-2^32, 2^32].
std::int64_t timestampDiff(std::uint64_t a, std::uint64_t b)
{
    constexpr std::uint64_t kMod = 1ull << 33;
    const std::uint64_t d = (a - b) & (kMod - 1);
    return d > (kMod >> 1) ? static_cast<std::int64_t>(d) - static_cast<std::int64_t>(kMod) : static_cast<std::int64_t>(d);
}
} // namespace

// PES checks (not TR 101 290) on the PIDs the PMTs say carry PES:
//   PES.1 a PES_packet_length that doesn't match the bytes before the next PES start;
//   PES.2 a payload_unit_start packet that doesn't begin with a PES start code;
//   PES.3 PTS_DTS_flags '01' (forbidden), a DTS later than its PTS, or on video and
//         audio PIDs a decode time (DTS, else PTS) going backwards without the
//         discontinuity_indicator.
// A PES that lost packets (CC error, sync loss) isn't judged on its length.
void Analyzer::checkPesStructure(const TsPacket& p, PesState& st, bool ccBroken)
{
    const auto d = p.payload;
    if (p.scrambling) { // TS-level scrambling hides the PES header
        st.active = false;
        st.lastDts.reset();
        return;
    }
    if (p.af.discontinuity) { // announced: data may be missing here (its CC jump is exempt too)
        st.lastDts.reset();
        st.active = false;
    }
    if (!p.pusi) {
        if (ccBroken)
            st.active = false;
        else if (st.active)
            st.received += d.size();
        return;
    }
    if (st.active && !ccBroken && st.declared != 0 && st.received != st.declared)
        raise(Indicator::PesLengthError, p.pid,
              std::format("PES_packet_length {} but {} bytes before the next PES", st.declared, st.received));
    st.active = false;
    if (d.size() < 3) return;
    if (d[0] != 0x00 || d[1] != 0x00 || d[2] != 0x01) {
        raise(Indicator::PesStartError, p.pid,
              std::format("payload_unit_start without a PES start code ({:02X} {:02X} {:02X})", d[0], d[1], d[2]));
        return;
    }
    if (d.size() < 6) return;
    st.active = true;
    st.declared = (std::size_t{d[4]} << 8) | d[5];
    st.received = d.size() - 6;

    switch (d[3]) { // stream_ids without the optional PES header
    case 0xBC: case 0xBE: case 0xBF: case 0xF0: case 0xF1: case 0xF2: case 0xF8: case 0xFF: return;
    default: break;
    }
    if (d.size() < 9 || (d[6] & 0xC0) != 0x80) return; // the optional header starts with '10'
    const int flags = d[7] >> 6;
    if (flags == 1) {
        raise(Indicator::PtsDtsError, p.pid, "PTS_DTS_flags '01' (forbidden)");
        return;
    }
    if (flags == 0 || d.size() < (flags == 3 ? 19u : 14u)) return;
    const std::uint64_t pts = readPesTimestamp(&d[9]);
    const std::uint64_t dts = flags == 3 ? readPesTimestamp(&d[14]) : pts;
    if (flags == 3)
        if (const auto ahead = timestampDiff(dts, pts); ahead > 0)
            raise(Indicator::PtsDtsError, p.pid, std::format("DTS {:.1f} ms after its PTS", ahead / 90.0));
    if (!st.orderChecked) return;
    if (st.lastDts)
        if (const auto step = timestampDiff(dts, *st.lastDts); step < 0)
            raise(Indicator::PtsDtsError, p.pid,
                  std::format("{} went back {:.1f} ms", flags == 3 ? "DTS" : "PTS", -step / 90.0));
    st.lastDts = dts;
}

// ---------------------------------------------------------------------------
// Timers and bitrate
// ---------------------------------------------------------------------------

void Analyzer::checkTimers()
{
    logStandard(); // settles held Priority 3 errors before the checks look at alarms_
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
    if (options_.priority3 != Priority3Mode::Off) checkPriority3Timers();
    logStandard();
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
    // Priority 3 in Auto before the stream is known to be DVB (or not DVB at all): not
    // reported. Timeouts repeat once per interval, so a table still missing once the
    // stream turns out to be DVB is reported then.
    if (info(i).priority == 3 && !held_.empty() && priority3Active()) logStandard(); // replay what's held first
    if (info(i).priority == 3 && !priority3Active()) {
        // DVB tables seen, but they could still be ISDB's: held until that's settled.
        if (!priority3Tentative()) return;
        if (kind == ErrorKind::Condition) { // already held and not cleared since: once (callers test alarms_)
            for (auto it = held_.rbegin(); it != held_.rend(); ++it)
                if (it->indicator == i && it->pid == pid) {
                    if (it->raise && it->kind == ErrorKind::Condition) return;
                    break;
                }
        }
        held_.push_back({now_, true, i, pid, std::move(detail), kind});
        return;
    }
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

void Analyzer::raiseContent(Indicator i, Pid pid, std::string detail)
{
    if (info(i).priority != kContentChecks || alarms_.contains(alarmKey(i, pid))) return;
    raise(i, pid, std::move(detail), ErrorKind::Condition);
}

void Analyzer::clearContent(Indicator i, Pid pid)
{
    if (info(i).priority == kContentChecks) clearCondition(i, pid);
}

// The condition behind an alarm has ended (PAT arrived, sync regained, ...). The
// alarm clears now unless a one-off error on the same key is still within its hold time.
void Analyzer::clearCondition(Indicator i, std::optional<Pid> pid)
{
    if (!held_.empty() && info(i).priority == 3 && !priority3Active()) {
        held_.push_back({now_, false, i, pid, {}, ErrorKind::Condition});
        return;
    }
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

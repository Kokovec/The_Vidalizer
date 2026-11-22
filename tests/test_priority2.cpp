// TR 101 290 Priority 2: each test injects one fault into a clean synthetic stream.
#include "core/analyzer.h"
#include "ts_builder.h"

#include <doctest/doctest.h>

#include <memory>
#include <set>

using namespace vid::core;
using namespace vid::test;
using namespace std::chrono_literals;

namespace {

constexpr Pid kVideo = 0x101; // also the PCR PID in defaultProgram()
constexpr Pid kAudio = 0x102;
constexpr std::size_t at(int ms) { return static_cast<std::size_t>(ms) * 4; } // 40 packets per 10 ms

std::uint64_t count(const Analyzer& a, Indicator i) { return a.indicator(i).count; }

std::uint64_t countPriority(const Analyzer& a, int priority)
{
    std::uint64_t n = 0;
    for (std::size_t i = 0; i < kIndicatorCount; ++i)
        if (kIndicatorInfo[i].priority == priority) n += count(a, static_cast<Indicator>(i));
    return n;
}

std::vector<Packet> spts(int ms = 3000)
{
    StreamSpec s;
    s.programs = {defaultProgram()};
    s.durationMs = ms;
    return makeStream(s);
}

// Held by pointer: the analyzer must not move (its callbacks and framer refer to it).
struct Result {
    explicit Result(const AnalyzerOptions& o) : analyzer(o) {}
    Analyzer analyzer;
    std::vector<ErrorEvent> errors;
};

std::unique_ptr<Result> run(const std::vector<Packet>& packets, AnalyzerOptions o = {})
{
    auto r = std::make_unique<Result>(o);
    r->analyzer.setErrorCallback([p = r.get()](const ErrorEvent& e) { p->errors.push_back(e); });
    r->analyzer.feed(flatten(packets));
    return r;
}

// Index of the first of `n` consecutive null packets at or after `from`.
std::size_t findNullRun(const std::vector<Packet>& packets, std::size_t n, std::size_t from)
{
    for (std::size_t i = from; i + n <= packets.size(); ++i) {
        bool ok = true;
        for (std::size_t k = 0; k < n && ok; ++k) ok = pidOf(packets[i + k]) == kNullPid;
        if (ok) return i;
    }
    FAIL("no null run");
    return 0;
}

std::vector<ErrorEvent> only(const std::unique_ptr<Result>& r, Indicator i)
{
    std::vector<ErrorEvent> out;
    for (const auto& e : r->errors)
        if (e.indicator == i) out.push_back(e);
    return out;
}

double sec(Time t) { return std::chrono::duration<double>(t).count(); }

// PCR field access (packets from makePacket with a PCR: adaptation field at byte 4).
bool hasPcr(const Packet& p) { return (p[3] & 0x20) && p[4] >= 7 && (p[5] & 0x10); }
std::uint64_t pcrOf(const Packet& p)
{
    const std::uint64_t base = (std::uint64_t{p[6]} << 25) | (std::uint64_t{p[7]} << 17) | (std::uint64_t{p[8]} << 9) |
                               (std::uint64_t{p[9]} << 1) | (p[10] >> 7);
    return base * 300 + (((p[10] & 0x01) << 8) | p[11]);
}
void setPcr(Packet& p, std::uint64_t pcr)
{
    const std::uint64_t base = pcr / 300, ext = pcr % 300;
    p[6] = static_cast<std::uint8_t>(base >> 25);
    p[7] = static_cast<std::uint8_t>(base >> 17);
    p[8] = static_cast<std::uint8_t>(base >> 9);
    p[9] = static_cast<std::uint8_t>(base >> 1);
    p[10] = static_cast<std::uint8_t>(((base & 1) << 7) | 0x7E | (ext >> 8));
    p[11] = static_cast<std::uint8_t>(ext & 0xFF);
}
void removePcr(Packet& p)
{
    p[5] &= static_cast<std::uint8_t>(~0x10);
    std::fill(p.begin() + 6, p.begin() + 12, std::uint8_t{0xFF}); // now stuffing
}
// Index of the first PCR packet at or after `ms`.
std::size_t pcrPacketAt(const std::vector<Packet>& packets, int ms)
{
    for (std::size_t i = at(ms); i < packets.size(); ++i)
        if (pidOf(packets[i]) == kVideo && hasPcr(packets[i])) return i;
    FAIL("no PCR packet");
    return 0;
}
std::size_t payloadOffset(const Packet& p) { return 4 + ((p[3] & 0x20) ? 1 + p[4] : 0); }

} // namespace

TEST_CASE("Priority 2: a clean stream raises nothing")
{
    const auto r = run(spts(5000));
    CHECK(countPriority(r->analyzer, 2) == 0);
    CHECK(countPriority(r->analyzer, 1) == 0);
    const PidStats& v = r->analyzer.pids().at(kVideo);
    CHECK(v.pcrConstantRate);
    REQUIRE(v.pcrAccuracyNs.has_value());
    CHECK(*v.pcrAccuracyNs < 50.0); // exact PCRs: only rounding
    // PCRs every 10 ms at exact packet positions; PSI/SI ahead of them in some ticks moves them a little later.
    CHECK(v.pcrIntervalMax >= 10ms);
    CHECK(v.pcrIntervalMax <= 12ms);
}

TEST_CASE("2.1 Transport_error: each packet with the TEI bit set")
{
    auto packets = spts();
    for (int ms : {500, 1500, 1510}) packets[findPacket(packets, kAudio, at(ms))][1] |= 0x80;
    const auto r = run(packets);
    const auto e = only(r, Indicator::TransportError);
    REQUIRE(e.size() == 3);
    CHECK(e[0].pid == kAudio);
    CHECK(r->analyzer.pids().at(kAudio).transportErrors == 3);
    CHECK(countPriority(r->analyzer, 2) == 3);
    CHECK(r->analyzer.transportErrorPackets() == 3);
}

static std::size_t packetsPidCount(const std::vector<Packet>& packets)
{
    std::set<Pid> pids;
    for (const auto& p : packets) pids.insert(pidOf(p));
    return pids.size();
}

TEST_CASE("2.1: a packet with TEI set doesn't count towards its (untrusted) PID")
{
    // As in a damaged satellite capture: the corrupted headers name PIDs that don't
    // exist, some with an "adaptation field" that parses as a PCR.
    auto packets = spts();
    const std::size_t goodAudio = [&] {
        std::size_t n = 0;
        for (const auto& p : packets) n += pidOf(p) == kAudio;
        return n;
    }();
    std::vector<Packet> out;
    for (std::size_t i = 0; i < packets.size(); ++i) {
        if (i % 50 == 3) {
            Packet bad = makePacket(static_cast<Pid>(0x0400 + i % 1000), 5, Bytes(100, 0xAB),
                                    {.pcr = 123'456'789ull * (i + 1), .scrambling = 2});
            bad[1] |= 0x80; // transport_error_indicator
            out.push_back(bad);
        }
        if (i % 97 == 5 && pidOf(packets[i]) == kAudio) { // TEI on a real PID too
            Packet bad = packets[i];
            bad[1] |= 0x80;
            out.push_back(bad);
        }
        out.push_back(packets[i]);
    }
    const auto r = run(out);
    const Analyzer& a = r->analyzer;
    CHECK(a.clockPid() == Pid{kVideo});      // no fake PCR took the clock
    CHECK(a.now() > 2900ms);                 // and stream time runs
    CHECK(a.pids().size() == packetsPidCount(packets));
    CHECK(a.pids().at(kAudio).packets == goodAudio);
    CHECK(a.transportErrorPackets() == out.size() - packets.size());
    CHECK(count(a, Indicator::TransportError) == out.size() - packets.size());
    CHECK(count(a, Indicator::ContinuityCountError) == 0);
    CHECK(count(a, Indicator::CatError) == 0);    // the "scrambled" bits are garbage too
    CHECK(count(a, Indicator::UnreferencedPid) == 0);
    for (const auto& e : r->errors)
        if (e.indicator == Indicator::TransportError) CHECK((!e.pid || *e.pid == kAudio));
}

TEST_CASE("2.2 CRC_error: SDT, PMT and PAT sections with a bad CRC")
{
    auto packets = spts();
    // An SDT section (table_id 0x42) on PID 0x0011, once with a good and once with a bad CRC.
    const Bytes sdt = finishSection({0x42, 0xF0, 0x00, 0x00, 0x01, 0xC1, 0x00, 0x00, 0xFF, 0x01, 0xFF});
    Bytes badSdt = sdt;
    badSdt[9] ^= 0x01;
    Bytes withPointer{0x00};
    withPointer.insert(withPointer.end(), sdt.begin(), sdt.end());
    Bytes badWithPointer{0x00};
    badWithPointer.insert(badWithPointer.end(), badSdt.begin(), badSdt.end());
    packets[findNullRun(packets, 1, at(400))] = makePacket(0x0011, 0, withPointer, {.pusi = true});
    packets[findNullRun(packets, 1, at(800))] = makePacket(0x0011, 1, badWithPointer, {.pusi = true});
    // And a corrupted PMT and PAT section (their CRC fails; the payload is otherwise intact).
    packets[findPacket(packets, 0x100, at(1200))][10] ^= 0x01;
    packets[findPacket(packets, kPatPid, at(1600))][12] ^= 0x01;

    const auto r = run(packets);
    const auto e = only(r, Indicator::CrcError);
    REQUIRE(e.size() == 3);
    CHECK(e[0].pid == Pid{0x0011});
    CHECK(e[0].detail.find("0x42") != std::string::npos);
    CHECK(e[1].pid == Pid{0x0100});
    CHECK(e[2].pid == kPatPid);
    CHECK(r->analyzer.pids().at(0x0011).crcErrors == 1);
    CHECK(count(r->analyzer, Indicator::PatError) == 0); // one PAT missing still leaves 200 ms gaps
}

TEST_CASE("2.2: a stuffing section (table_id 0x72) has no CRC to check")
{
    // Long-form stuffing with arbitrary bytes, as some multiplexers send on the EIT PID.
    auto packets = spts();
    Bytes payload{0x00, 0x72, 0xB0, 20};
    payload.insert(payload.end(), 20, 0xA5);
    packets[findNullRun(packets, 1, at(400))] = makePacket(0x0012, 0, payload, {.pusi = true});
    packets[findNullRun(packets, 1, at(900))] = makePacket(0x0011, 0, payload, {.pusi = true});
    const auto r = run(packets);
    CHECK(count(r->analyzer, Indicator::CrcError) == 0);
    CHECK(r->analyzer.pids().at(0x0012).crcErrors == 0);
}

TEST_CASE("2.3a PCR_repetition_error: PCRs more than 40 ms apart")
{
    auto packets = spts();
    // PCRs every 10 ms; remove four in a row: a 50 ms gap.
    for (int ms : {1010, 1020, 1030, 1040}) removePcr(packets[pcrPacketAt(packets, ms)]);
    const auto r = run(packets);
    const auto e = only(r, Indicator::PcrRepetitionError);
    REQUIRE(e.size() == 1);
    CHECK(e[0].pid == kVideo);
    CHECK_MESSAGE(e[0].detail.find("PCR interval 4") != std::string::npos, e[0].detail); // about 50 ms
    CHECK(sec(e[0].time) == doctest::Approx(1.05).epsilon(0.01));
    CHECK(r->analyzer.pids().at(kVideo).pcrIntervalMax > 45ms);
    CHECK(r->analyzer.pids().at(kVideo).pcrIntervalMax < 52ms);
    CHECK(count(r->analyzer, Indicator::PcrDiscontinuityError) == 0);
    SUBCASE("a 40 ms gap is allowed")
    {
        auto ok = spts();
        for (int ms : {1010, 1020, 1030}) removePcr(ok[pcrPacketAt(ok, ms)]);
        CHECK(count(run(ok)->analyzer, Indicator::PcrRepetitionError) == 0);
    }
}

TEST_CASE("2.3b PCR_discontinuity_indicator_error: jumps without the flag")
{
    auto packets = spts();
    const std::size_t i = pcrPacketAt(packets, 1500);
    SUBCASE("forward 200 ms")
    {
        for (std::size_t k = i; k < packets.size(); ++k)
            if (pidOf(packets[k]) == kVideo && hasPcr(packets[k])) setPcr(packets[k], pcrOf(packets[k]) + 5'400'000);
        const auto r = run(packets);
        const auto e = only(r, Indicator::PcrDiscontinuityError);
        REQUIRE(e.size() == 1);
        CHECK(e[0].detail.find("PCR jumped 2") != std::string::npos); // 200 ms + one interval
        CHECK(count(r->analyzer, Indicator::PcrRepetitionError) == 0);
        CHECK(count(r->analyzer, Indicator::PcrAccuracyError) == 0); // the fit starts over after the jump
    }
    SUBCASE("backwards")
    {
        for (std::size_t k = i; k < packets.size(); ++k)
            if (pidOf(packets[k]) == kVideo && hasPcr(packets[k])) setPcr(packets[k], pcrOf(packets[k]) - 2'700'000);
        const auto r = run(packets);
        const auto e = only(r, Indicator::PcrDiscontinuityError);
        REQUIRE(e.size() == 1);
        CHECK_MESSAGE(e[0].detail.find("PCR went back 89.5 ms") != std::string::npos, e[0].detail); // 100 ms less one interval
    }
    SUBCASE("a late PCR whose value matches the time that passed is 2.3a, not 2.3b")
    {
        // The clock's own PID: 19 PCRs missing, a 200 ms gap.
        for (int ms = 1510; ms < 1700; ms += 10) removePcr(packets[pcrPacketAt(packets, ms)]);
        const auto r = run(packets);
        CHECK(count(r->analyzer, Indicator::PcrDiscontinuityError) == 0);
        const auto e = only(r, Indicator::PcrRepetitionError);
        REQUIRE(e.size() == 1);
        CHECK_MESSAGE(e[0].detail.find("PCR interval 20") != std::string::npos, e[0].detail);
    }
    SUBCASE("a second program's PCR every 200 ms (ISDB-T 1-seg) is 2.3a, not 2.3b")
    {
        StreamSpec s;
        s.programs = {defaultProgram(1, 0x100), defaultProgram(2, 0x200)};
        auto mpts = makeStream(s);
        int n = 0;
        for (auto& pk : mpts)
            if (pidOf(pk) == 0x201 && hasPcr(pk) && n++ % 20 != 0) removePcr(pk);
        const auto r = run(mpts);
        CHECK(count(r->analyzer, Indicator::PcrDiscontinuityError) == 0);
        CHECK(count(r->analyzer, Indicator::PcrRepetitionError) > 5);
        for (const auto& e : only(r, Indicator::PcrRepetitionError)) CHECK(e.pid == Pid{0x201});
    }
    SUBCASE("with discontinuity_indicator set: allowed")
    {
        for (std::size_t k = i; k < packets.size(); ++k)
            if (pidOf(packets[k]) == kVideo && hasPcr(packets[k])) setPcr(packets[k], pcrOf(packets[k]) + 5'400'000);
        packets[i][5] |= 0x80; // discontinuity_indicator
        const auto r = run(packets);
        CHECK(count(r->analyzer, Indicator::PcrDiscontinuityError) == 0);
        CHECK(count(r->analyzer, Indicator::ContinuityCountError) == 0);
    }
}

TEST_CASE("2.4 PCR_accuracy_error: constant-bitrate PCRs off by more than 500 ns")
{
    auto packets = spts();
    // +2 us (54 ticks) on one PCR, +300 ns (8 ticks) on another: only the first is out.
    const std::size_t bad = pcrPacketAt(packets, 1500);
    setPcr(packets[bad], pcrOf(packets[bad]) + 54);
    const std::size_t small = pcrPacketAt(packets, 2500);
    setPcr(packets[small], pcrOf(packets[small]) + 8);
    const auto r = run(packets);
    const auto e = only(r, Indicator::PcrAccuracyError);
    REQUIRE(e.size() == 1);
    CHECK(e[0].pid == kVideo);
    CHECK(sec(e[0].time) == doctest::Approx(1.5).epsilon(0.01));
    CHECK(e[0].detail.find("+19") != std::string::npos); // about +1980 ns
    const PidStats& v = r->analyzer.pids().at(kVideo);
    CHECK(v.pcrConstantRate);
    CHECK(*v.pcrAccuracyNs == doctest::Approx(1980).epsilon(0.05));
    CHECK(count(r->analyzer, Indicator::PcrRepetitionError) == 0);
}

TEST_CASE("2.4 isn't judged on a variable-bitrate stream")
{
    // Remove most null packets in every other 100 ms: the packet rate between PCRs
    // swings far more than 2%, so the PCR's position says nothing about its accuracy.
    auto packets = spts();
    std::vector<Packet> vbr;
    for (std::size_t i = 0; i < packets.size(); ++i) {
        const bool thin = (i / at(100)) % 2 == 1;
        if (thin && pidOf(packets[i]) == kNullPid && i % 4 != 0) continue;
        vbr.push_back(packets[i]);
    }
    const auto r = run(vbr);
    CHECK(count(r->analyzer, Indicator::PcrAccuracyError) == 0);
    CHECK_FALSE(r->analyzer.pids().at(kVideo).pcrConstantRate);
}

TEST_CASE("2.4 isn't judged without null packets (VBR output such as VLC's)")
{
    // The same constant packet rate and the same +2 us PCR fault as above, but the
    // null packets are carried as data on another PID: without stuffing the stream
    // can't be shown to be constant-rate, so the PCR isn't judged.
    auto packets = spts();
    const std::size_t bad = pcrPacketAt(packets, 1500);
    setPcr(packets[bad], pcrOf(packets[bad]) + 54);
    std::uint8_t cc = 0;
    for (auto& p : packets)
        if (pidOf(p) == kNullPid) p = makePacket(0x0300, cc++ & 0x0F, Bytes(184, 0xAA));
    const auto r = run(packets);
    CHECK(count(r->analyzer, Indicator::PcrAccuracyError) == 0);
    CHECK_FALSE(r->analyzer.pids().at(kVideo).pcrConstantRate);
    CHECK_FALSE(r->analyzer.pids().at(kVideo).pcrAccuracyNs);
}

TEST_CASE("2.5 PTS_error: a flowing video PID without a PTS for more than 700 ms")
{
    auto packets = spts(4000);
    // PES starts every 40 ms; drop the PTS from those between 1.0 and 2.0 s.
    for (std::size_t i = at(1000); i < at(2000); ++i) {
        Packet& p = packets[i];
        if (pidOf(p) != kVideo || !(p[1] & 0x40)) continue;
        const std::size_t pes = payloadOffset(p);
        p[pes + 7] &= 0x3F; // PTS_DTS_flags = 00
    }
    AnalyzerOptions o;
    std::vector<AlarmEvent> alarms;
    Analyzer a(o);
    a.setAlarmCallback([&](const AlarmEvent& e) {
        if (e.indicator == Indicator::PtsError) alarms.push_back(e);
    });
    a.feed(flatten(packets));
    REQUIRE(alarms.size() == 2); // raised, then cleared by the next PTS
    CHECK(alarms[0].pid == kVideo);
    CHECK(sec(alarms[0].time) == doctest::Approx(1.67).epsilon(0.02)); // last PTS at 0.96 s + 0.7 s
    CHECK(alarms[1].transition == AlarmTransition::Cleared);
    CHECK(sec(alarms[1].time) == doctest::Approx(2.0).epsilon(0.01));
    CHECK(alarms[1].errors == 1);
    CHECK(count(a, Indicator::PidError) == 0);
}

TEST_CASE("2.5 isn't raised for a PID that stopped (1.6 covers it), or one that's scrambled")
{
    SUBCASE("stopped")
    {
        auto packets = spts(4000);
        for (std::size_t i = at(1000); i < at(3000); ++i)
            if (pidOf(packets[i]) == kAudio) packets[i] = makePacket(kNullPid, 0, Bytes(184, 0xFF));
        renumberCc(packets, kAudio);
        const auto r = run(packets);
        CHECK(count(r->analyzer, Indicator::PtsError) == 0);
    }
    SUBCASE("scrambled")
    {
        auto packets = spts(4000);
        for (std::size_t i = at(1000); i < at(3000); ++i)
            if (pidOf(packets[i]) == kAudio) packets[i][3] |= 0x80; // transport_scrambling_control = 10
        AnalyzerOptions o;
        Analyzer a(o);
        a.feed(flatten(packets));
        CHECK(count(a, Indicator::PtsError) == 0);
    }
}

TEST_CASE("2.6 CAT_error: scrambled packets with no CAT, and a wrong table_id on PID 1")
{
    auto scrambled = spts(4000);
    for (std::size_t i = at(1000); i < at(3500); ++i)
        if (pidOf(scrambled[i]) == kAudio) scrambled[i][3] |= 0x80;

    SUBCASE("no CAT: raised, repeated once a second")
    {
        const auto r = run(scrambled);
        const auto e = only(r, Indicator::CatError);
        REQUIRE(e.size() == 3); // at about 1.0, 2.0 and 3.0 s
        CHECK(e[0].pid == Pid{0x0001});
        CHECK(e[0].detail.find("PID 0x0102") != std::string::npos);
        CHECK(sec(e[1].time - e[0].time) == doctest::Approx(1.0).epsilon(0.02));
        CHECK(r->analyzer.activeAlarms().size() == 1); // still no CAT at the end
    }
    SUBCASE("with a CAT: fine")
    {
        Bytes cat{0x00};
        const Bytes section = finishSection({0x01, 0xB0, 0x00, 0xFF, 0xFF, 0xC1, 0x00, 0x00});
        cat.insert(cat.end(), section.begin(), section.end());
        scrambled[findNullRun(scrambled, 1, at(200))] = makePacket(0x0001, 0, cat, {.pusi = true});
        const auto r = run(scrambled);
        CHECK(count(r->analyzer, Indicator::CatError) == 0);
    }
    SUBCASE("wrong table_id on PID 1")
    {
        auto packets = spts();
        Bytes notCat{0x00};
        const Bytes section = finishSection({0x02, 0xB0, 0x00, 0xFF, 0xFF, 0xC1, 0x00, 0x00});
        notCat.insert(notCat.end(), section.begin(), section.end());
        packets[findNullRun(packets, 1, at(200))] = makePacket(0x0001, 0, notCat, {.pusi = true});
        const auto r = run(packets);
        const auto e = only(r, Indicator::CatError);
        REQUIRE(e.size() == 1);
        CHECK(e[0].detail.find("table_id 0x02") != std::string::npos);
    }
}

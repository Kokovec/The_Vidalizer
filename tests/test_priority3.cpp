// TR 101 290 Priority 3 (DVB SI): each test injects one fault into a clean synthetic
// stream, which carries NIT, SDT and EIT p/f every second and a TDT every 5 s.
#include "core/analyzer.h"
#include "ts_builder.h"

#include <doctest/doctest.h>

#include <memory>

using namespace vid::core;
using namespace vid::test;
using namespace std::chrono_literals;

namespace {

constexpr std::size_t at(int ms) { return static_cast<std::size_t>(ms) * 4; } // 40 packets per 10 ms

std::uint64_t count(const Analyzer& a, Indicator i) { return a.indicator(i).count; }

std::uint64_t countPriority(const Analyzer& a, int priority)
{
    std::uint64_t n = 0;
    for (std::size_t i = 0; i < kIndicatorCount; ++i)
        if (kIndicatorInfo[i].priority == priority) n += count(a, static_cast<Indicator>(i));
    return n;
}

std::vector<Packet> stream(int ms, bool dvbSi = true)
{
    StreamSpec s;
    s.programs = {defaultProgram()};
    s.durationMs = ms;
    s.dvbSi = dvbSi;
    return makeStream(s);
}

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

std::vector<ErrorEvent> only(const std::unique_ptr<Result>& r, Indicator i)
{
    std::vector<ErrorEvent> out;
    for (const auto& e : r->errors)
        if (e.indicator == i) out.push_back(e);
    return out;
}

double sec(Time t) { return std::chrono::duration<double>(t).count(); }

// Puts `section` in the first null packet at or after `ms` on `pid`, then renumbers
// that PID's continuity counters.
void putSection(std::vector<Packet>& packets, Pid pid, const Bytes& section, int ms)
{
    Bytes payload{0x00};
    payload.insert(payload.end(), section.begin(), section.end());
    payload.resize(184, 0xFF);
    for (std::size_t i = at(ms); i < packets.size(); ++i)
        if (pidOf(packets[i]) == kNullPid) {
            packets[i] = makePacket(pid, 0, payload, {.pusi = true});
            renumberCc(packets, pid);
            return;
        }
    FAIL("no null packet");
}

// Replaces every packet of `pid` from `fromMs` to `toMs` with a null packet.
void dropPid(std::vector<Packet>& packets, Pid pid, int fromMs, int toMs)
{
    for (std::size_t i = at(fromMs); i < std::min(packets.size(), at(toMs)); ++i)
        if (pidOf(packets[i]) == pid) packets[i] = makePacket(kNullPid, 0, Bytes(184, 0xFF));
    renumberCc(packets, pid);
}

// Packets of a PID nobody refers to, one every 10 ms from `fromMs` to `toMs`.
void addPid(std::vector<Packet>& packets, Pid pid, int fromMs, int toMs)
{
    for (int ms = fromMs; ms < toMs; ms += 10)
        for (std::size_t i = at(ms); i < at(ms + 10); ++i)
            if (pidOf(packets[i]) == kNullPid) {
                packets[i] = makePacket(pid, 0, Bytes(184, 0xAA));
                break;
            }
    renumberCc(packets, pid);
}

} // namespace

TEST_CASE("Priority 3: a stream with full DVB SI raises nothing")
{
    const auto r = run(stream(35000));
    CHECK(countPriority(r->analyzer, 3) == 0);
    CHECK(countPriority(r->analyzer, 2) == 0);
    CHECK(countPriority(r->analyzer, 1) == 0);
}

TEST_CASE("Priority 3 on a stream without DVB SI, and turned off")
{
    const auto packets = stream(35000, false);
    SUBCASE("on: every missing table is reported")
    {
        const auto r = run(packets);
        CHECK(only(r, Indicator::SdtActualError).front().detail == "no SDT_actual (table_id 0x42) for more than 2 s");
        CHECK(sec(only(r, Indicator::SdtActualError).front().time) == doctest::Approx(2.0).epsilon(0.01));
        CHECK(count(r->analyzer, Indicator::EitActualError) == 0); // no SDT to announce an EIT: 3.5a reports it
        CHECK(sec(only(r, Indicator::NitActualError).front().time) == doctest::Approx(10.0).epsilon(0.01));
        CHECK(only(r, Indicator::NitActualError).front().pid == Pid{0x0010});
        CHECK(sec(only(r, Indicator::TdtError).front().time) == doctest::Approx(30.0).epsilon(0.01));
        CHECK(count(r->analyzer, Indicator::NitOtherError) == 0); // the "other" tables are optional
        CHECK(count(r->analyzer, Indicator::SdtOtherError) == 0);
        CHECK(count(r->analyzer, Indicator::EitOtherError) == 0);
    }
    SUBCASE("off")
    {
        AnalyzerOptions o;
        o.priority3 = false;
        const auto r = run(packets, o);
        CHECK(countPriority(r->analyzer, 3) == 0);
    }
}

TEST_CASE("3.1 NIT: wrong table_id, sections too close, NIT_other gone")
{
    SUBCASE("table_id 0x42 on PID 0x0010")
    {
        auto packets = stream(3000);
        putSection(packets, 0x0010, makeSdt(1, 1, {1}), 1500);
        const auto e = only(run(packets), Indicator::NitActualError);
        REQUIRE(e.size() == 1);
        CHECK(e[0].detail == "table_id 0x42 on PID 0x0010");
    }
    SUBCASE("the same section again within 25 ms")
    {
        auto packets = stream(3000);
        putSection(packets, 0x0010, makeNit(StreamSpec::kNetworkId), 1010); // 10 ms after the one at 1 s
        const auto e = only(run(packets), Indicator::NitActualError);
        REQUIRE(e.size() == 1);
        CHECK(e[0].detail.find("again after") != std::string::npos);
    }
    SUBCASE("NIT_other seen once, then absent for more than 10 s")
    {
        auto packets = stream(15000);
        Bytes other = makeNit(0x0002);
        other[0] = 0x41;
        other = finishSection(Bytes(other.begin(), other.end() - 4)); // fix the CRC for the new table_id
        putSection(packets, 0x0010, other, 1500);
        const auto r = run(packets);
        const auto e = only(r, Indicator::NitOtherError);
        REQUIRE(e.size() == 1);
        CHECK(sec(e[0].time) == doctest::Approx(11.5).epsilon(0.01));
        CHECK(count(r->analyzer, Indicator::NitActualError) == 0);
    }
}

TEST_CASE("3.2 SI_repetition_error: a table repeated less often than its maximum")
{
    SUBCASE("BAT (10 s max) at 1.5 s and 13 s")
    {
        auto packets = stream(14000);
        Bytes bat = makeSdt(0x1234, 1, {}, 0x4A); // a BAT has the same header shape as an SDT
        putSection(packets, 0x0011, bat, 1500);
        putSection(packets, 0x0011, bat, 13000);
        const auto e = only(run(packets), Indicator::SiRepetitionError);
        REQUIRE(e.size() == 1);
        CHECK(e[0].pid == Pid{0x0011});
        CHECK(e[0].detail.find("table_id 0x4A") != std::string::npos);
        CHECK_MESSAGE(e[0].detail.find("(max 10000 ms)") != std::string::npos, e[0].detail);
    }
    SUBCASE("an SDT gap already reported as 3.5a isn't reported again as 3.2")
    {
        auto packets = stream(6000);
        dropPid(packets, 0x0011, 1500, 4500); // SDTs at 2, 3 and 4 s missing: 3 s gap
        const auto r = run(packets);
        CHECK(count(r->analyzer, Indicator::SdtActualError) >= 1);
        CHECK(count(r->analyzer, Indicator::SiRepetitionError) == 0);
    }
}

TEST_CASE("3.4a Unreferenced_PID: a PID nobody refers to, for more than 0.5 s")
{
    SUBCASE("raised once, half a second after it appears")
    {
        auto packets = stream(4000);
        addPid(packets, 0x0300, 1000, 3000);
        const auto r = run(packets);
        const auto e = only(r, Indicator::UnreferencedPid);
        REQUIRE(e.size() == 1);
        CHECK(e[0].pid == Pid{0x0300});
        CHECK(sec(e[0].time) == doctest::Approx(1.5).epsilon(0.02));
    }
    SUBCASE("an EMM PID announced in the CAT is referenced")
    {
        auto packets = stream(4000);
        // CAT with a CA_descriptor: CA_system_id 0x0B00, CA_PID 0x0300.
        const Bytes cat = finishSection({0x01, 0xB0, 0x00, 0xFF, 0xFF, 0xC1, 0x00, 0x00, 0x09, 0x04, 0x0B, 0x00, 0xE3, 0x00});
        putSection(packets, 0x0001, cat, 500);
        addPid(packets, 0x0300, 1000, 3000);
        CHECK(count(run(packets)->analyzer, Indicator::UnreferencedPid) == 0);
    }
    SUBCASE("reserved PIDs (below 0x20) and null packets don't count")
    {
        auto packets = stream(4000);
        addPid(packets, 0x0015, 1000, 3000);
        CHECK(count(run(packets)->analyzer, Indicator::UnreferencedPid) == 0);
    }
}

TEST_CASE("3.5 SDT: SDT_actual missing, and a wrong table_id")
{
    SUBCASE("missing for more than 2 s, then back")
    {
        auto packets = stream(6000);
        dropPid(packets, 0x0011, 1500, 4500);
        const auto r = run(packets);
        const auto e = only(r, Indicator::SdtActualError);
        REQUIRE(e.size() == 1);
        CHECK(sec(e[0].time) == doctest::Approx(3.0).epsilon(0.02)); // last at 1 s + 2 s
        CHECK(r->analyzer.activeAlarms().empty()); // cleared when it came back at 5 s
    }
    SUBCASE("table_id 0x40 on PID 0x0011")
    {
        auto packets = stream(3000);
        putSection(packets, 0x0011, makeNit(1), 1500);
        const auto e = only(run(packets), Indicator::SdtActualError);
        REQUIRE(e.size() == 1);
        CHECK(e[0].detail == "table_id 0x40 on PID 0x0011");
    }
}

TEST_CASE("3.6 EIT: EIT p/f actual missing, only one p/f section, wrong table_id")
{
    SUBCASE("missing for more than 2 s")
    {
        auto packets = stream(6000);
        dropPid(packets, 0x0012, 1500, 4500);
        const auto e = only(run(packets), Indicator::EitActualError);
        REQUIRE(e.size() == 1);
        CHECK(e[0].pid == Pid{0x0012});
    }
    SUBCASE("section 1 (following) missing")
    {
        StreamSpec s;
        s.programs = {defaultProgram()};
        s.durationMs = 6000;
        auto packets = makeStream(s);
        // Remove the second EIT packet of each second (section 1).
        for (std::size_t i = 0; i < packets.size(); ++i) {
            if (pidOf(packets[i]) != 0x0012) continue;
            const std::size_t next = findPacket(packets, 0x0012, i + 1);
            if (next < packets.size() && next - i < 5) packets[next] = makePacket(kNullPid, 0, Bytes(184, 0xFF));
        }
        renumberCc(packets, 0x0012);
        const auto r = run(packets);
        const auto e = only(r, Indicator::EitPfError);
        REQUIRE_FALSE(e.empty());
        CHECK(e[0].detail.find("no section 1 (following)") != std::string::npos);
        CHECK(sec(e[0].time) == doctest::Approx(3.0).epsilon(0.02)); // first seen at 0 s; still missing after 2 s
    }
    SUBCASE("last_section_number 0")
    {
        auto packets = stream(3000);
        putSection(packets, 0x0012, makeEitPf(7, 1, 1, 0, 0), 1500);
        const auto e = only(run(packets), Indicator::EitPfError);
        REQUIRE(e.size() == 1);
        CHECK(e[0].detail.find("last_section_number 0") != std::string::npos);
    }
    SUBCASE("table_id 0x42 on PID 0x0012")
    {
        auto packets = stream(3000);
        putSection(packets, 0x0012, makeSdt(1, 1, {1}), 1500);
        CHECK(only(run(packets), Indicator::EitActualError).size() == 1);
    }
}

TEST_CASE("3.6a: EIT p/f is only required when the SDT announces it")
{
    // A stream with NIT/SDT/TDT but no EIT, as a DVB-H data multiplex has.
    auto build = [](bool announced) {
        StreamSpec s;
        s.programs = {defaultProgram()};
        s.durationMs = 6000;
        auto packets = makeStream(s);
        // No EIT at all; the SDT says whether there should be one.
        for (auto& p : packets)
            if (pidOf(p) == 0x0012) p = makePacket(kNullPid, 0, Bytes(184, 0xFF));
        for (auto& p : packets) {
            if (pidOf(p) != 0x0011 || !(p[1] & 0x40)) continue;
            Bytes payload{0x00};
            const Bytes sdt = makeSdt(1, StreamSpec::kNetworkId, {1}, 0x42, announced);
            payload.insert(payload.end(), sdt.begin(), sdt.end());
            payload.resize(184, 0xFF);
            p = makePacket(0x0011, 0, payload, {.pusi = true});
        }
        renumberCc(packets, 0x0011);
        return packets;
    };
    SUBCASE("EIT_present_following_flag = 0 for every service: no EIT expected")
    {
        const auto r = run(build(false));
        CHECK(count(r->analyzer, Indicator::EitActualError) == 0);
        CHECK(count(r->analyzer, Indicator::SdtActualError) == 0);
        REQUIRE(r->analyzer.services().size() == 1);
        CHECK_FALSE(r->analyzer.services().at(1).eitPresentFollowing);
    }
    SUBCASE("announced but missing: 3.6a")
    {
        const auto r = run(build(true));
        CHECK(count(r->analyzer, Indicator::EitActualError) >= 1);
    }
}

TEST_CASE("3.7 RST: a wrong table_id on PID 0x0013")
{
    auto packets = stream(3000);
    putSection(packets, 0x0013, makeSdt(1, 1, {1}), 1500);
    const auto e = only(run(packets), Indicator::RstError);
    REQUIRE(e.size() == 1);
    CHECK(e[0].detail == "table_id 0x42 on PID 0x0013");
}

TEST_CASE("3.8 TDT: missing for more than 30 s, and a wrong table_id")
{
    SUBCASE("missing")
    {
        auto packets = stream(40000);
        dropPid(packets, 0x0014, 1000, 40000); // only the TDT at 0 s
        const auto e = only(run(packets), Indicator::TdtError);
        REQUIRE(e.size() == 1);
        CHECK(sec(e[0].time) == doctest::Approx(30.0).epsilon(0.01));
    }
    SUBCASE("table_id 0x42 on PID 0x0014")
    {
        auto packets = stream(3000);
        putSection(packets, 0x0014, makeSdt(1, 1, {1}), 1500);
        const auto e = only(run(packets), Indicator::TdtError);
        REQUIRE(e.size() == 1);
        CHECK(e[0].detail == "table_id 0x42 on PID 0x0014");
    }
}

#include "core/analyzer.h"
#include "ts_builder.h"

#include <doctest/doctest.h>

using namespace vid::core;
using namespace vid::test;

namespace {

std::uint64_t count(const Analyzer& a, Indicator i) { return a.indicator(i).count; }

std::uint64_t totalErrors(const Analyzer& a)
{
    std::uint64_t n = 0;
    for (std::size_t i = 0; i < kIndicatorCount; ++i) n += count(a, static_cast<Indicator>(i));
    return n;
}

StreamSpec spts(int durationMs = 3000)
{
    StreamSpec s;
    s.programs = {defaultProgram()};
    s.durationMs = durationMs;
    return s;
}

Analyzer run(const std::vector<Packet>& packets, AnalyzerOptions o = {}, std::size_t packetSize = 188)
{
    Analyzer a(o);
    const Bytes bytes = flatten(packets, packetSize);
    // Feed in uneven chunks to exercise buffering across packet boundaries.
    for (std::size_t off = 0; off < bytes.size(); off += 1000)
        a.feed(std::span(bytes).subspan(off, std::min<std::size_t>(1000, bytes.size() - off)));
    return a;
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

} // namespace

TEST_CASE("clean SPTS: PSI is parsed and no errors are raised")
{
    const Analyzer a = run(makeStream(spts()));
    CHECK(totalErrors(a) == 0);
    CHECK(a.inSync());
    CHECK(a.packetSize() == 188);
    CHECK(a.totalPackets() == 12000);
    CHECK(a.transportStreamId() == std::uint16_t{1});

    REQUIRE(a.programs().size() == 1);
    const ProgramInfo& prog = a.programs().at(1);
    CHECK(prog.pmtPid == 0x100);
    REQUIRE(prog.pmt);
    CHECK(prog.pmt->pcrPid == 0x101);
    REQUIRE(prog.pmt->streams.size() == 2);
    CHECK(prog.pmt->streams[0].streamType == 0x1B);

    // One packet per 10 ms on each elementary stream = 150.4 kbit/s.
    CHECK(a.pids().at(0x102).bitrate == doctest::Approx(150400).epsilon(0.02));
    CHECK(a.pids().at(0x101).pcrCount == 300);
}

TEST_CASE("clean MPTS with two programs")
{
    StreamSpec s = spts();
    s.programs = {defaultProgram(1, 0x100), defaultProgram(2, 0x200)};
    const Analyzer a = run(makeStream(s));
    CHECK(totalErrors(a) == 0);
    REQUIRE(a.programs().size() == 2);
    CHECK(a.programs().at(1).pmt.has_value());
    REQUIRE(a.programs().at(2).pmt.has_value());
    CHECK(a.programs().at(2).pmt->streams[1].pid == 0x202);
}

TEST_CASE("204-byte packets and leading garbage are handled")
{
    std::vector<Packet> packets = makeStream(spts(1000));
    Bytes bytes(37, 0x00);
    const Bytes ts = flatten(packets, 204);
    bytes.insert(bytes.end(), ts.begin(), ts.end());
    Analyzer a;
    a.feed(bytes);
    CHECK(a.packetSize() == 204);
    CHECK(a.bytesSkipped() == 37);
    CHECK(a.totalPackets() == packets.size());
    CHECK(totalErrors(a) == 0);
}

TEST_CASE("1.2 Sync_byte_error: a single corrupted sync byte does not lose sync")
{
    auto packets = makeStream(spts(1000));
    packets[findNullRun(packets, 1, 1000)][0] = 0x00;
    const Analyzer a = run(packets);
    CHECK(count(a, Indicator::SyncByteError) == 1);
    CHECK(count(a, Indicator::TsSyncLoss) == 0);
    CHECK(a.totalPackets() == packets.size()); // still analyzed: only its first byte is wrong
    CHECK(totalErrors(a) == 1);
}

TEST_CASE("1.2 Sync_byte_error on a data packet doesn't also make a CC error")
{
    auto packets = makeStream(spts(1000));
    const std::size_t i = findPacket(packets, 0x101, 2000); // video, with CC
    packets[i][0] = 0x00;
    const Analyzer a = run(packets);
    CHECK(count(a, Indicator::SyncByteError) == 1);
    CHECK(count(a, Indicator::ContinuityCountError) == 0);
    CHECK(count(a, Indicator::TsSyncLoss) == 0);
    CHECK(a.pids().at(0x101).packets == static_cast<std::uint64_t>(std::count_if(
                                            packets.begin(), packets.end(), [](const Packet& p) { return pidOf(p) == 0x101; })));
    CHECK(totalErrors(a) == 1);
}

TEST_CASE("1.1 TS_sync_loss: two corrupted sync bytes lose sync; it is regained")
{
    auto packets = makeStream(spts(1000));
    const std::size_t i = findNullRun(packets, 2, 1000);
    packets[i][0] = 0x00;
    packets[i + 1][0] = 0x00;
    const Analyzer a = run(packets);
    CHECK(count(a, Indicator::TsSyncLoss) == 1);
    CHECK(count(a, Indicator::SyncByteError) == 2);
    CHECK(count(a, Indicator::ContinuityCountError) == 0);
    CHECK(a.inSync());
    // The first corrupted packet is still analyzed (sync not yet lost); the second isn't.
    CHECK(a.totalPackets() == packets.size() - 1);
}

TEST_CASE("1.4 Continuity_count_error")
{
    auto packets = makeStream(spts());
    const Pid audio = 0x102;
    const std::size_t i = findPacket(packets, audio, 2000);

    SUBCASE("lost packet")
    {
        packets.erase(packets.begin() + static_cast<std::ptrdiff_t>(i));
        const Analyzer a = run(packets);
        CHECK(count(a, Indicator::ContinuityCountError) == 1);
        CHECK(a.pids().at(audio).ccErrors == 1);
        REQUIRE_FALSE(a.events().empty());
        CHECK(a.events().front().pid == audio);
    }
    SUBCASE("one duplicate is allowed")
    {
        packets.insert(packets.begin() + static_cast<std::ptrdiff_t>(i) + 1, packets[i]);
        CHECK(count(run(packets), Indicator::ContinuityCountError) == 0);
    }
    SUBCASE("a packet occurring three times is an error")
    {
        const Packet dup = packets[i];
        packets.insert(packets.begin() + static_cast<std::ptrdiff_t>(i) + 1, {dup, dup});
        CHECK(count(run(packets), Indicator::ContinuityCountError) == 1);
    }
    SUBCASE("CC jump with discontinuity_indicator is accepted, without it is an error")
    {
        const Pid video = 0x101; // carries an adaptation field with PCR
        const std::size_t v = findPacket(packets, video, 2000);
        renumberCc(packets, video, v, static_cast<std::uint8_t>(ccOf(packets[v]) + 5));
        CHECK(count(run(packets), Indicator::ContinuityCountError) == 1);
        packets[v][5] |= 0x80; // discontinuity_indicator
        CHECK(count(run(packets), Indicator::ContinuityCountError) == 0);
    }
    SUBCASE("packets without payload don't advance CC")
    {
        Packet afOnly = makePacket(audio, ccOf(packets[i]), {});
        packets.insert(packets.begin() + static_cast<std::ptrdiff_t>(i) + 1, afOnly);
        CHECK(count(run(packets), Indicator::ContinuityCountError) == 0);
    }
}

TEST_CASE("1.3 PAT_error")
{
    SUBCASE("PAT every 400 ms is fine")
    {
        StreamSpec s = spts();
        s.patIntervalMs = 400;
        CHECK(count(run(makeStream(s)), Indicator::PatError) == 0);
    }
    SUBCASE("PAT every 600 ms is an error")
    {
        StreamSpec s = spts();
        s.patIntervalMs = 600;
        const Analyzer a = run(makeStream(s));
        CHECK(count(a, Indicator::PatError) >= 4);
        CHECK(count(a, Indicator::PmtError) == 0);
    }
    SUBCASE("no PAT at all")
    {
        auto packets = makeStream(spts());
        for (auto& p : packets)
            if (pidOf(p) == kPatPid) p = makePacket(kNullPid, 0, Bytes(184, 0xFF));
        const Analyzer a = run(packets);
        CHECK(count(a, Indicator::PatError) >= 5);
        CHECK(a.programs().empty());
    }
    SUBCASE("a table_id other than 0x00 on PID 0")
    {
        auto packets = makeStream(spts());
        std::vector<Packet> wrong;
        Packetizer pk;
        pk.section(wrong, kPatPid, makePat(1, 0, {{1, 0x100}}, 0x02));
        packets[findNullRun(packets, 1, 2000)] = wrong[0];
        renumberCc(packets, kPatPid);
        const Analyzer a = run(packets);
        CHECK(count(a, Indicator::PatError) == 1);
        CHECK(count(a, Indicator::ContinuityCountError) == 0);
    }
    SUBCASE("scrambled PID 0")
    {
        auto packets = makeStream(spts());
        packets[findPacket(packets, kPatPid, 2000)][3] |= 0x80;
        CHECK(count(run(packets), Indicator::PatError) == 1);
    }
}

TEST_CASE("1.5 PMT_error")
{
    SUBCASE("PMT every 600 ms is an error")
    {
        StreamSpec s = spts();
        s.pmtIntervalMs = 600;
        const Analyzer a = run(makeStream(s));
        CHECK(count(a, Indicator::PmtError) >= 4);
        CHECK(count(a, Indicator::PatError) == 0);
    }
    SUBCASE("one program's PMT missing in an MPTS")
    {
        StreamSpec s = spts();
        s.programs = {defaultProgram(1, 0x100), defaultProgram(2, 0x200)};
        auto packets = makeStream(s);
        for (auto& p : packets)
            if (pidOf(p) == 0x200) p = makePacket(kNullPid, 0, Bytes(184, 0xFF));
        const Analyzer a = run(packets);
        CHECK(count(a, Indicator::PmtError) >= 5);
        for (const auto& e : a.events()) CHECK(e.pid == Pid{0x200});
        CHECK(a.programs().at(1).pmt.has_value());
        CHECK_FALSE(a.programs().at(2).pmt.has_value());
    }
    SUBCASE("scrambled PMT PID")
    {
        auto packets = makeStream(spts());
        packets[findPacket(packets, 0x100, 2000)][3] |= 0x80;
        CHECK(count(run(packets), Indicator::PmtError) == 1);
    }
}

TEST_CASE("1.6 PID_error: a referenced PID disappears")
{
    auto packets = makeStream(spts(8000));
    const Pid audio = 0x102;
    for (std::size_t i = 4000; i < packets.size(); ++i) // from 1 s on
        if (pidOf(packets[i]) == audio) packets[i] = makePacket(kNullPid, 0, Bytes(184, 0xFF));

    const Analyzer a = run(packets);
    CHECK(count(a, Indicator::PidError) == 1); // at about 6 s
    REQUIRE(a.indicator(Indicator::PidError).lastTime);
    CHECK(std::chrono::duration<double>(*a.indicator(Indicator::PidError).lastTime).count() ==
          doctest::Approx(6.0).epsilon(0.01));

    AnalyzerOptions shortTimeout;
    shortTimeout.pidTimeout = 2s;
    CHECK(count(run(packets, shortTimeout), Indicator::PidError) == 3); // at about 3, 5 and 7 s
}

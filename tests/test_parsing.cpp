#include "core/analyzer.h"
#include "core/crc32.h"
#include "core/psi.h"
#include "core/section.h"
#include "core/ts_packet.h"
#include "ts_builder.h"

#include <doctest/doctest.h>

#include <string_view>

using namespace vid::core;
using namespace vid::test;

TEST_CASE("CRC-32/MPEG-2 check value")
{
    constexpr std::string_view s = "123456789";
    const Bytes data(s.begin(), s.end());
    CHECK(crc32Mpeg2(data) == 0x0376E6E7u);
}

TEST_CASE("CRC over a whole section including its CRC is zero")
{
    const Bytes pat = makePat(1, 0, {{1, 0x100}});
    CHECK(sectionCrcValid(pat));
    Bytes bad = pat;
    bad[9] ^= 0x01;
    CHECK_FALSE(sectionCrcValid(bad));
}

TEST_CASE("packet header and PCR parsing")
{
    const std::uint64_t pcr = 1234567890123ull % PcrClock::kPcrWrap;
    const Packet raw = makePacket(0x1ABC, 7, Bytes(10, 0x11), {.pusi = true, .pcr = pcr, .discontinuity = true});
    const TsPacket p = parsePacket(raw);
    CHECK(p.pid == 0x1ABC);
    CHECK(p.pusi);
    CHECK(p.cc == 7);
    CHECK_FALSE(p.malformed);
    CHECK(p.hasAdaptation());
    CHECK(p.hasPayload());
    CHECK(p.af.discontinuity);
    REQUIRE(p.af.pcr.has_value());
    CHECK(*p.af.pcr == pcr);
    CHECK(p.payload.size() == 10);
    CHECK(p.payload[0] == 0x11);
}

TEST_CASE("adaptation field length out of range is flagged as malformed")
{
    Packet raw = makePacket(0x100, 0, Bytes(100, 0));
    raw[4] = 183; // too long when a payload is present
    CHECK(parsePacket(raw).malformed);
}

TEST_CASE("PAT and PMT section parsing")
{
    const auto pat = parsePatSection(makePat(0x1234, 5, {{0, 0x10}, {1, 0x100}, {2, 0x200}}));
    REQUIRE(pat);
    CHECK(pat->transportStreamId == 0x1234);
    CHECK(pat->version == 5);
    REQUIRE(pat->entries.size() == 3);
    CHECK(pat->entries[0].programNumber == 0);
    CHECK(pat->entries[0].pid == 0x10);
    CHECK(pat->entries[2].pid == 0x200);

    const auto pmt = parsePmtSection(makePmt(7, 3, 0x101, {{0x1B, 0x101}, {0x0F, 0x102}}));
    REQUIRE(pmt);
    CHECK(pmt->programNumber == 7);
    CHECK(pmt->version == 3);
    CHECK(pmt->pcrPid == 0x101);
    REQUIRE(pmt->streams.size() == 2);
    CHECK(pmt->streams[0].streamType == 0x1B);
    CHECK(pmt->streams[1].pid == 0x102);
}

TEST_CASE("section reassembly across packets")
{
    std::vector<std::pair<std::uint8_t, Pid>> streams;
    for (Pid i = 0; i < 50; ++i) streams.emplace_back(0x06, static_cast<Pid>(0x200 + i)); // > 184 bytes
    const Bytes pmt = makePmt(1, 0, 0x200, streams);
    REQUIRE(pmt.size() > 184);

    std::vector<Packet> packets;
    Packetizer pk;
    pk.section(packets, 0x100, pmt);
    REQUIRE(packets.size() == 2);

    SectionAssembler sa;
    std::vector<Bytes> got;
    for (const auto& raw : packets)
        sa.push(parsePacket(raw), [&](std::span<const std::uint8_t> s) { got.emplace_back(s.begin(), s.end()); });
    REQUIRE(got.size() == 1);
    CHECK(got[0] == pmt);
    const auto parsed = parsePmtSection(got[0]);
    REQUIRE(parsed);
    CHECK(parsed->streams.size() == 50);
}

TEST_CASE("two sections in one packet, and a section finishing before the pointer")
{
    const Bytes a = makePat(1, 0, {{1, 0x100}});
    const Bytes b = makePat(1, 1, {{2, 0x200}});

    SectionAssembler sa;
    std::vector<Bytes> got;
    auto sink = [&](std::span<const std::uint8_t> s) { got.emplace_back(s.begin(), s.end()); };

    // Packet 1: pointer 0, section a, section b, then the first 5 bytes of a third section.
    Bytes payload{0x00};
    payload.insert(payload.end(), a.begin(), a.end());
    payload.insert(payload.end(), b.begin(), b.end());
    payload.insert(payload.end(), a.begin(), a.begin() + 5); // packet ends here
    sa.push(parsePacket(makePacket(0, 0, payload, {.pusi = true})), sink);
    CHECK(got.size() == 2);

    // Packet 2: pointer = rest of the third section, then a new section b.
    Bytes p2{static_cast<std::uint8_t>(a.size() - 5)};
    p2.insert(p2.end(), a.begin() + 5, a.end());
    p2.insert(p2.end(), b.begin(), b.end());
    p2.resize(184, 0xFF);
    sa.push(parsePacket(makePacket(0, 1, p2, {.pusi = true})), sink);
    REQUIRE(got.size() == 4);
    CHECK(got[0] == a);
    CHECK(got[1] == b);
    CHECK(got[2] == a);
    CHECK(got[3] == b);
}

TEST_CASE("PCR clock tracks a constant-bitrate stream")
{
    StreamSpec spec;
    spec.programs = {defaultProgram()};
    spec.durationMs = 3000;
    const auto packets = makeStream(spec);
    Analyzer a;
    a.feed(flatten(packets));
    // Time starts at the first PCR (after the PSI/SI at t = 0); packets are 250 us apart;
    // the last is packet 11999.
    const std::size_t firstPcr = findPacket(packets, 0x101);
    CHECK(std::chrono::duration<double>(a.now()).count() == doctest::Approx((11999.0 - static_cast<double>(firstPcr)) * 0.00025));
    CHECK(a.clockPid() == Pid{0x101});
}

namespace {
// PAT, PMT and a PCR every 100 ms, then `counts[k]` video packets in interval k
// (no PCR): a variable-bitrate stream like ffmpeg's default mpegts output. With
// `pcrUntilMs`, PCRs stop after that time (the packets keep coming).
std::vector<Packet> vbrStream(const std::vector<int>& counts, int intervals, int pcrUntilMs = 1 << 30)
{
    const ProgramSpec prog = defaultProgram();
    const Bytes pat = makePat(1, 0, {{prog.number, prog.pmtPid}});
    const Bytes pmt = makePmt(prog.number, 0, prog.pcrPid, prog.streams);
    std::vector<Packet> out;
    Packetizer pk;
    for (int k = 0; k < intervals; ++k) {
        pk.section(out, kPatPid, pat);
        pk.section(out, prog.pmtPid, pmt);
        const std::uint64_t pcr = 2'700'000ull * static_cast<std::uint64_t>(k); // 100 ms
        if (k * 100 <= pcrUntilMs)
            out.push_back(makePacket(prog.pcrPid, pk.nextCc(prog.pcrPid), Bytes(176, 0xAA), {.pcr = pcr}));
        for (int i = 0; i < counts[static_cast<std::size_t>(k) % counts.size()]; ++i)
            out.push_back(makePacket(prog.pcrPid, pk.nextCc(prog.pcrPid), Bytes(184, 0xAA)));
        out.push_back(makePacket(prog.streams[1].second, pk.nextCc(prog.streams[1].second), Bytes(184, 0xAA)));
    }
    return out;
}
} // namespace

TEST_CASE("PCR clock: a variable-bitrate stream doesn't run the clock ahead")
{
    // Packets per 100 ms in a real ffmpeg file whose PATs were flagged late: 273, 190,
    // 68, 88, 42, 13, 5, 26, 19, 63, ... (less the 4 PAT/PMT/PCR/audio packets here).
    const std::vector<int> counts = {269, 186, 64, 84, 38, 9, 1, 22, 15, 59, 54, 55, 62, 66, 114, 114, 118};
    Analyzer a;
    std::vector<AlarmEvent> alarms;
    a.setAlarmCallback([&](const AlarmEvent& e) { alarms.push_back(e); });
    Time last{0};
    bool monotonic = true;
    a.setPacketCallback([&](std::span<const std::uint8_t>, Pid, Time t) {
        monotonic = monotonic && t >= last;
        last = t;
    });
    a.feed(flatten(vbrStream(counts, 50))); // 5 s
    // PCRs every 100 ms are a real 2.3a error; the clock is about Priority 1 timing.
    CHECK(std::none_of(alarms.begin(), alarms.end(), [](const AlarmEvent& e) { return info(e.indicator).priority == 1; }));
    CHECK(a.indicator(Indicator::PatError).count == 0);
    CHECK(a.indicator(Indicator::PmtError).count == 0);
    CHECK(monotonic);
    // The last PCR is at 4.9 s; the packets after it are held at most one interval on.
    const double end = std::chrono::duration<double>(a.now()).count();
    CHECK(end >= 4.9);
    CHECK(end <= 5.0 + 1e-6);
}

TEST_CASE("PCR clock: a flagged discontinuity")
{
    // Constant 40 packets per 100 ms for 5 s; at 2 s, 300 ms of packets are lost and
    // the next PCR carries the discontinuity_indicator (as capture devices do).
    auto packets = vbrStream({40}, 50);
    const auto pcrPacketAt = [&](std::uint64_t pcr) {
        for (std::size_t i = 0; i < packets.size(); ++i)
            if (pidOf(packets[i]) == 0x101 && (packets[i][3] & 0x20) && (packets[i][5] & 0x10)) {
                const auto& p = packets[i];
                const std::uint64_t base = (std::uint64_t{p[6]} << 25) | (std::uint64_t{p[7]} << 17) |
                                           (std::uint64_t{p[8]} << 9) | (std::uint64_t{p[9]} << 1) | (p[10] >> 7);
                if (base * 300 == pcr) return i;
            }
        FAIL("no such PCR");
        return std::size_t{0};
    };
    SUBCASE("a forward step: the time passed")
    {
        const std::size_t from = pcrPacketAt(2'700'000ull * 20), to = pcrPacketAt(2'700'000ull * 23);
        packets[to][5] |= 0x80; // discontinuity_indicator
        packets.erase(packets.begin() + static_cast<std::ptrdiff_t>(from), packets.begin() + static_cast<std::ptrdiff_t>(to));
        Analyzer a;
        a.feed(flatten(packets));
        // The clock doesn't jump (that would fake PAT/PMT gaps); elapsed() has the step.
        const double end = std::chrono::duration<double>(a.elapsed()).count(); // last PCR 4.9 s, then held
        CHECK(end >= 4.9);                                                      // (without the step: about 4.6)
        CHECK(end <= 5.0 + 1e-6);
        CHECK(std::chrono::duration<double>(a.now()).count() < 4.7);
        CHECK(a.indicator(Indicator::PatError).count == 0);
    }
    SUBCASE("a new time base (backwards): rebased, no time lost or added")
    {
        for (std::size_t i = pcrPacketAt(2'700'000ull * 20); i < packets.size(); ++i)
            if (pidOf(packets[i]) == 0x101 && (packets[i][3] & 0x20) && (packets[i][5] & 0x10)) {
                auto& p = packets[i];
                const std::uint64_t base = ((std::uint64_t{p[6]} << 25) | (std::uint64_t{p[7]} << 17) |
                                            (std::uint64_t{p[8]} << 9) | (std::uint64_t{p[9]} << 1) | (p[10] >> 7)) -
                                           900'000; // 10 s back
                p[6] = static_cast<std::uint8_t>(base >> 25);
                p[7] = static_cast<std::uint8_t>(base >> 17);
                p[8] = static_cast<std::uint8_t>(base >> 9);
                p[9] = static_cast<std::uint8_t>(base >> 1);
                p[10] = static_cast<std::uint8_t>(((base & 1) << 7) | (p[10] & 0x7F));
                if (base + 900'000 == 2'700'000ull * 20 / 300) p[5] |= 0x80;
            }
        Analyzer a;
        a.feed(flatten(packets));
        CHECK(std::chrono::duration<double>(a.now()).count() == doctest::Approx(4.9).epsilon(0.03));
        CHECK(a.elapsed() == a.now()); // a step back isn't time that passed
    }
}

TEST_CASE("PCR clock: time keeps running when the PCR stops")
{
    // Constant 40 packets per 100 ms; PCRs stop after 1 s, PAT/PMT/video continue
    // for another 4 s. The clock holds for kLatePcr, then runs on the packet rate.
    Analyzer a;
    a.feed(flatten(vbrStream({40}, 50, 1000)));
    const double end = std::chrono::duration<double>(a.now()).count();
    CHECK(end == doctest::Approx(5.0 - 1.0).epsilon(0.02)); // 5 s of packets, less the 1 s hold
    CHECK(a.indicator(Indicator::PatError).count == 0);     // PATs keep coming at the extrapolated rate
}

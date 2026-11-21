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
    Analyzer a;
    a.feed(flatten(makeStream(spec)));
    // Time starts at the first PCR (packet 2, after PAT and PMT); packets are 250 us apart;
    // the last is packet 11999.
    CHECK(std::chrono::duration<double>(a.now()).count() == doctest::Approx((11999 - 2) * 0.00025));
    CHECK(a.clockPid() == Pid{0x101});
}

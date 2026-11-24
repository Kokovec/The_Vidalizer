// SCTE 35 cue messages: the spec's sample messages, and cues found on a PID the PMT
// marks as stream_type 0x86 (with the pre-roll from the PCR).
#include "core/analyzer.h"
#include "core/scte35.h"
#include "ts_builder.h"

#include <doctest/doctest.h>

using namespace vid::core;
using namespace vid::test;

namespace {

// SCTE 35 2019, 14.2: splice_insert, out of network, with a 60.3 s break (auto return).
const Bytes kSpliceInsert = {0xFC, 0x30, 0x2F, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xFF, 0xFF, 0xF0, 0x14, 0x05, 0x48, 0x00, 0x00,
                             0x8F, 0x7F, 0xEF, 0xFE, 0x73, 0x69, 0xC0, 0x2E, 0xFE, 0x00, 0x52, 0xCC, 0xF5, 0x00, 0x00, 0x00, 0x00,
                             0x00, 0x0A, 0x00, 0x08, 0x43, 0x55, 0x45, 0x49, 0x00, 0x00, 0x01, 0x35, 0x62, 0xDB, 0xA3, 0x0A};
// SCTE 35 2019, 14.1: time_signal with a segmentation_descriptor (Provider Placement
// Opportunity Start, 307 s, an Airing ID UPID).
const Bytes kTimeSignal = {0xFC, 0x30, 0x34, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xFF, 0xFF, 0xF0, 0x05, 0x06, 0xFE, 0x72, 0xBD, 0x00, 0x50,
                           0x00, 0x1E, 0x02, 0x1C, 0x43, 0x55, 0x45, 0x49, 0x48, 0x00, 0x00, 0x8E, 0x7F, 0xCF, 0x00, 0x01, 0xA5, 0x99,
                           0xB0, 0x08, 0x08, 0x00, 0x00, 0x00, 0x00, 0x2C, 0xA0, 0xA1, 0x8A, 0x34, 0x02, 0x00, 0x9A, 0xC9, 0xD1, 0x7E};

constexpr Pid kCue = 0x1F0;

} // namespace

TEST_CASE("SCTE 35: the spec's splice_insert sample")
{
    REQUIRE(sectionCrcValid(kSpliceInsert));
    std::string why;
    const auto s = parseSpliceInfo(kSpliceInsert, &why);
    REQUIRE_MESSAGE(s, why);
    CHECK(s->commandType == 0x05);
    CHECK(*s->eventId == 1207959695u);
    CHECK_FALSE(s->cancel);
    CHECK(s->outOfNetwork);
    CHECK(s->programSplice);
    CHECK_FALSE(s->immediate);
    CHECK(*s->spliceTime == 1936310318);
    CHECK(*s->breakDuration == 5426421);
    CHECK(s->autoReturn);
    CHECK(s->segmentations.empty()); // an avail_descriptor only
    CHECK(describeSplice(*s) == "splice_insert #1207959695 OUT, break 60.3 s (auto return)");
}

TEST_CASE("SCTE 35: the spec's time_signal sample with a segmentation descriptor")
{
    REQUIRE(sectionCrcValid(kTimeSignal));
    const auto s = parseSpliceInfo(kTimeSignal);
    REQUIRE(s);
    CHECK(s->commandType == 0x06);
    CHECK(*s->spliceTime == 1924989008);
    REQUIRE(s->segmentations.size() == 1);
    const auto& g = s->segmentations[0];
    CHECK(g.eventId == 0x4800008Eu);
    CHECK(g.typeId == 0x34);
    CHECK(*g.duration == 27630000); // 307 s
    CHECK(g.upidType == 0x08);
    CHECK(g.upid == "000000002CA0A18A");
    CHECK(g.segmentNum == 2);
    CHECK(describeSplice(*s) ==
          "time_signal; seg #1207959694 Provider Placement Opportunity Start, 307.0 s, segment 2, UPID 0x08 000000002CA0A18A");

    // Cut short: an error, not a crash.
    for (std::size_t n = 4; n < kTimeSignal.size() - 4; ++n) {
        Bytes cut(kTimeSignal.begin(), kTimeSignal.begin() + static_cast<std::ptrdiff_t>(n));
        cut[1] = static_cast<std::uint8_t>(0x30 | (((n - 3) >> 8) & 0x0F));
        cut[2] = static_cast<std::uint8_t>(n - 3);
        std::string why;
        if (!parseSpliceInfo(cut, &why)) CHECK_FALSE(why.empty());
    }
}

TEST_CASE("SCTE 35: cues on a stream_type 0x86 PID become cue events, with the pre-roll")
{
    StreamSpec spec;
    ProgramSpec p = defaultProgram();
    p.streams.push_back({0x86, kCue});
    spec.programs = {p};
    spec.dvbSi = false;
    spec.durationMs = 3000;
    auto packets = makeStream(spec);
    // The builder fills every stream with PES; the cue PID carries only what we put there.
    for (auto& pk : packets)
        if (pidOf(pk) == kCue) pk = makePacket(kNullPid, 0, {});

    // At 1 s: a splice_insert due 4 s after the PCR there, then the time_signal sample.
    constexpr std::uint64_t kPcrPerPacket = 27'000ull * StreamSpec::kTickMs / StreamSpec::kPacketsPerTick;
    const std::size_t at = packets.size() / 3;
    Bytes insert(kSpliceInsert.begin(), kSpliceInsert.end() - 4);
    const std::uint64_t splice = at * kPcrPerPacket / 300 + 4 * 90'000;
    insert[20] = static_cast<std::uint8_t>(0xFE | ((splice >> 32) & 1));
    for (int i = 0; i < 4; ++i) insert[21 + static_cast<std::size_t>(i)] = static_cast<std::uint8_t>(splice >> (24 - 8 * i));
    Packetizer pk;
    std::vector<Packet> cue;
    pk.section(cue, kCue, finishSection(insert));
    pk.section(cue, kCue, kTimeSignal);
    Bytes bad = kTimeSignal;
    bad[20] ^= 0x01; // a CRC error: counted on the PID, not 2.2
    pk.section(cue, kCue, bad);
    for (std::size_t i = 0; i < cue.size(); ++i) packets[at + 10 * i] = cue[i];

    Analyzer a;
    std::vector<CueEvent> seen;
    a.setCueCallback([&](const CueEvent& e) { seen.push_back(e); });
    for (const auto& pkt : packets) a.feed(pkt);

    REQUIRE(seen.size() == 2);
    CHECK(seen[0].pid == kCue);
    REQUIRE(seen[0].info);
    CHECK(seen[0].info->outOfNetwork);
    REQUIRE(seen[0].preRoll);
    CHECK(*seen[0].preRoll == doctest::Approx(4.0).epsilon(0.01));
    CHECK(seen[0].time > Time{0});
    CHECK(seen[1].info->commandType == 0x06);
    CHECK_FALSE(seen[1].preRoll); // hours away from this stream's PCR
    CHECK(a.cueCount() == 2);
    CHECK(a.cues().size() == 2);
    CHECK(a.pids().at(kCue).crcErrors == 1);
    CHECK(a.indicator(Indicator::CrcError).count == 0);
    CHECK(a.indicator(Indicator::UnreferencedPid).count == 0);
}

// ---------------------------------------------------------------------------
// The server buffers cues as events (heartbeats left out).

#include "server/probes.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <thread>

TEST_CASE("SCTE 35: a probe buffers cue messages, without splice_null heartbeats")
{
    StreamSpec spec;
    ProgramSpec p = defaultProgram();
    p.streams.push_back({0x86, kCue});
    spec.programs = {p};
    spec.dvbSi = false;
    auto packets = makeStream(spec);
    for (auto& pk : packets)
        if (pidOf(pk) == kCue) pk = makePacket(kNullPid, 0, {});
    Packetizer pk;
    std::vector<Packet> cue;
    pk.section(cue, kCue, kSpliceInsert);
    // splice_null: the same header, command 0x00 of length 0, no descriptors.
    pk.section(cue, kCue, finishSection({0xFC, 0x30, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xFF, 0xFF, 0xF0, 0x00, 0x00, 0x00, 0x00}));
    pk.section(cue, kCue, kTimeSignal);
    for (std::size_t i = 0; i < cue.size(); ++i) packets[1000 + 10 * i] = cue[i];

    const auto file = std::filesystem::temp_directory_path() / "vidalizer_test_scte35.ts";
    {
        std::ofstream out(file, std::ios::binary);
        for (const auto& pkt : packets) out.write(reinterpret_cast<const char*>(pkt.data()), static_cast<std::streamsize>(pkt.size()));
    }
    {
        vid::server::ProbeManager probes;
        vid::server::ProbeConfig c;
        c.source = file.string();
        const auto id = probes.add(c);
        REQUIRE(id);
        for (int i = 0; i < 200 && probes.summary(*id)->at("state") == "Running"; ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        probes.pump();
        const auto cues = probes.events(*id, vid::server::EventKind::Cues, 0, 100)->at("events");
        REQUIRE(cues.size() == 2);
        CHECK(cues[0]["command"] == "splice_insert");
        CHECK(cues[0]["out"] == true);
        CHECK(cues[0]["duration"].get<double>() == doctest::Approx(60.293).epsilon(0.001));
        CHECK(cues[1]["command"] == "time_signal");
        CHECK(cues[1]["segmentations"][0]["type"] == "Provider Placement Opportunity Start");
        CHECK(probes.snapshot(*id)->at("cueCount") == 3);
    }
    std::filesystem::remove(file);
}

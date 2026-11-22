// PES checks (not TR 101 290): PES.1 length, PES.2 start code, PES.3 PTS/DTS order;
// and audio in PES private data recognised from its descriptors (for 2.5).
#include "core/analyzer.h"
#include "ts_builder.h"

#include <doctest/doctest.h>

using namespace vid::core;
using namespace vid::test;

namespace {

constexpr Pid kVideo = 0x101; // also the PCR PID in defaultProgram()
constexpr Pid kAudio = 0x102; // stream_type 0x0F; a PES every 40 ms over 4 packets (736 bytes)
constexpr std::size_t kAudioPesAfterLength = 4 * 184 - 6;

std::vector<Packet> spts(int ms = 3000)
{
    StreamSpec s;
    s.programs = {defaultProgram()};
    s.durationMs = ms;
    s.dvbSi = false;
    return makeStream(s);
}

std::size_t payloadOffset(const Packet& p) { return 4 + ((p[3] & 0x20) ? 1 + p[4] : 0); }

// Indices of the packets on `pid` that start a PES.
std::vector<std::size_t> pesStarts(const std::vector<Packet>& packets, Pid pid)
{
    std::vector<std::size_t> out;
    for (std::size_t i = 0; i < packets.size(); ++i)
        if (pidOf(packets[i]) == pid && (packets[i][1] & 0x40)) out.push_back(i);
    return out;
}

void setPesLength(Packet& p, std::size_t length)
{
    const std::size_t o = payloadOffset(p);
    p[o + 4] = static_cast<std::uint8_t>(length >> 8);
    p[o + 5] = static_cast<std::uint8_t>(length);
}

void writeTimestamp(std::uint8_t* b, std::uint8_t prefix, std::uint64_t ts)
{
    b[0] = static_cast<std::uint8_t>((prefix << 4) | ((ts >> 29) & 0x0E) | 1);
    b[1] = static_cast<std::uint8_t>(ts >> 22);
    b[2] = static_cast<std::uint8_t>(((ts >> 14) & 0xFE) | 1);
    b[3] = static_cast<std::uint8_t>(ts >> 7);
    b[4] = static_cast<std::uint8_t>(((ts << 1) & 0xFE) | 1);
}

void setPts(Packet& p, std::uint64_t pts) { writeTimestamp(&p[payloadOffset(p) + 9], 0x2, pts); }

std::uint64_t ptsOf(const Packet& p)
{
    const std::uint8_t* b = &p[payloadOffset(p) + 9];
    return (std::uint64_t{(b[0] >> 1) & 0x07u} << 30) | (std::uint64_t{b[1]} << 22) | (std::uint64_t{b[2]} >> 1 << 15) |
           (std::uint64_t{b[3]} << 7) | (b[4] >> 1);
}

std::uint64_t count(const Analyzer& a, Indicator i) { return a.indicator(i).count; }

struct Run {
    Analyzer analyzer{AnalyzerOptions{}};
    std::vector<ErrorEvent> errors;
    explicit Run(const std::vector<Packet>& packets)
    {
        analyzer.setErrorCallback([this](const ErrorEvent& e) {
            if (info(e.indicator).priority == kPesChecks) errors.push_back(e);
        });
        analyzer.feed(flatten(packets));
    }
};

} // namespace

TEST_CASE("PES checks: a clean stream raises nothing")
{
    auto packets = spts();
    for (std::size_t i : pesStarts(packets, kAudio)) setPesLength(packets[i], kAudioPesAfterLength);
    const Run r(packets);
    CHECK(r.errors.empty());
}

TEST_CASE("PES.1 PES_packet_length_error: a length that doesn't match the bytes that follow")
{
    auto packets = spts();
    const auto starts = pesStarts(packets, kAudio);
    for (std::size_t i : starts) setPesLength(packets[i], kAudioPesAfterLength);
    setPesLength(packets[starts[10]], 9); // as in a real fault: 9 declared, 730 sent
    {
        const Run r(packets);
        REQUIRE(r.errors.size() == 1);
        CHECK(r.errors[0].indicator == Indicator::PesLengthError);
        CHECK(r.errors[0].pid == kAudio);
        CHECK(r.errors[0].detail == "PES_packet_length 9 but 730 bytes before the next PES");
    }
    // The same PES missing a packet is a CC error, not also a length error.
    auto lost = packets;
    lost[findPacket(packets, kAudio, starts[10] + 1)] = makePacket(kNullPid, 0, Bytes(184, 0xFF)); // its next packet
    const Run r(lost);
    CHECK(count(r.analyzer, Indicator::ContinuityCountError) == 1);
    CHECK(r.errors.empty());
}

TEST_CASE("PES.2 PES_start_code_error: payload_unit_start without 00 00 01")
{
    auto packets = spts();
    const auto starts = pesStarts(packets, kAudio);
    packets[starts[5]][payloadOffset(packets[starts[5]]) + 2] = 0x02;
    const Run r(packets);
    REQUIRE(r.errors.size() == 1);
    CHECK(r.errors[0].indicator == Indicator::PesStartError);
    CHECK(r.errors[0].pid == kAudio);
}

TEST_CASE("PES.3 PTS_DTS_order_error")
{
    SUBCASE("a PTS going back, as in a real fault (1 s back)")
    {
        auto packets = spts();
        const auto starts = pesStarts(packets, kVideo);
        setPts(packets[starts[20]], ptsOf(packets[starts[20]]) - 90'000);
        const Run r(packets);
        // The bad PES goes back 1 s; the next one goes forward again (allowed).
        REQUIRE(r.errors.size() == 1);
        CHECK(r.errors[0].indicator == Indicator::PtsDtsError);
        CHECK(r.errors[0].pid == kVideo);
        CHECK(r.errors[0].detail.starts_with("PTS went back"));
    }
    SUBCASE("allowed with the discontinuity_indicator")
    {
        auto packets = spts();
        const auto starts = pesStarts(packets, kAudio);
        Packet& p = packets[starts[20]];
        Bytes payload(p.begin() + static_cast<std::ptrdiff_t>(payloadOffset(p)), p.end());
        payload.resize(182);
        Packet q = makePacket(kAudio, ccOf(p), payload, {.pusi = true, .discontinuity = true});
        setPts(q, ptsOf(p) - 900'000);
        p = q;
        const Run r(packets);
        CHECK(r.errors.empty());
    }
    SUBCASE("PTS_DTS_flags 01, and a DTS after its PTS")
    {
        auto packets = spts();
        const auto starts = pesStarts(packets, kAudio);
        packets[starts[5]][payloadOffset(packets[starts[5]]) + 7] = 0x40; // DTS only
        // PTS and DTS with the DTS 10 ms later; header_data_length 10.
        Packet& p = packets[starts[10]];
        const std::size_t o = payloadOffset(p);
        const std::uint64_t pts = ptsOf(p);
        p[o + 7] = 0xC0;
        p[o + 8] = 10;
        writeTimestamp(&p[o + 9], 0x3, pts);
        writeTimestamp(&p[o + 14], 0x1, pts + 900);
        const Run r(packets);
        REQUIRE(r.errors.size() == 2);
        CHECK(r.errors[0].detail == "PTS_DTS_flags '01' (forbidden)");
        CHECK(r.errors[1].detail == "DTS 10.0 ms after its PTS");
    }
    SUBCASE("across the 33-bit wrap")
    {
        auto packets = spts();
        const std::uint64_t base = (1ull << 33) - 90'000; // wraps 1 s in
        for (std::size_t i : pesStarts(packets, kVideo)) setPts(packets[i], (ptsOf(packets[i]) + base) & ((1ull << 33) - 1));
        const Run r(packets);
        CHECK(r.errors.empty());
    }
}

TEST_CASE("audio coding from the stream_type, or from the descriptors of PES private data")
{
    CHECK(audioCoding({0x03, 0x100, {}}) == AudioCoding::Mpeg);
    CHECK(audioCoding({0x11, 0x100, {}}) == AudioCoding::AacLatm);
    CHECK(audioCoding({0x06, 0x100, {0x0A, 0x04, 'e', 'n', 'g', 0x00, 0x6A, 0x01, 0x00}}) == AudioCoding::Ac3);
    CHECK(audioCoding({0x06, 0x100, {0x7A, 0x01, 0x00}}) == AudioCoding::Eac3);
    CHECK(audioCoding({0x06, 0x100, {0x7F, 0x02, 0x15, 0x00}}) == AudioCoding::Ac4);
    CHECK(audioCoding({0x06, 0x100, {0x05, 0x04, 'E', 'A', 'C', '3'}}) == AudioCoding::Eac3);
    CHECK(audioCoding({0x06, 0x100, {0x56, 0x05, 'e', 'n', 'g', 0x10, 0x88}}) == AudioCoding::None); // teletext
    CHECK(audioCoding({0x1B, 0x100, {}}) == AudioCoding::None);
}

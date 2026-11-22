// DVB SI content: SDT service names, DVB text, PID labels; the session's error queue.
#include "app/session.h"
#include "core/analyzer.h"
#include "core/describe.h"
#include "ts_builder.h"

#include <doctest/doctest.h>

#include <fstream>
#include <thread>

using namespace vid;
using namespace vid::core;
using namespace vid::test;
using namespace std::chrono_literals;

namespace {
Bytes text(std::initializer_list<int> b)
{
    Bytes out;
    for (int v : b) out.push_back(static_cast<std::uint8_t>(v));
    return out;
}
Bytes ascii(std::string_view s) { return Bytes(s.begin(), s.end()); }
} // namespace

TEST_CASE("DVB text to UTF-8")
{
    CHECK(dvbTextToUtf8(ascii("CNN")) == "CNN");                                   // default table
    CHECK(dvbTextToUtf8(text({'C', 0x86, 'N', 0x87, 'N'})) == "CNN");             // emphasis codes dropped
    CHECK(dvbTextToUtf8(text({'A', 0x8A, 'B'})) == "A B");                        // line break
    CHECK(dvbTextToUtf8(text({0x15, 0xC3, 0xA9, 't', 0xC3, 0xA9})) == "été");     // UTF-8
    CHECK(dvbTextToUtf8(text({0x10, 0x00, 0x01, 0xE9, 't', 0xE9})) == "été");     // ISO 8859-1
    CHECK(dvbTextToUtf8(text({0x01, 0xBF, 0xD5, 0xE0, 0xD2, 0xEB, 0xD9})) == "Первый"); // ISO 8859-5
    CHECK(dvbTextToUtf8(text({0x11, 0x00, 'O', 0x00, 'K'})) == "OK");             // UCS-2
    CHECK(dvbTextToUtf8({}).empty());
}

TEST_CASE("SDT section parsing")
{
    const Bytes sdt = makeSdt(0x0001, 0x0002, {1001, 1002});
    const auto s = parseSdtSection(sdt);
    REQUIRE(s);
    CHECK(s->transportStreamId == 1);
    CHECK(s->originalNetworkId == 2);
    REQUIRE(s->services.size() == 2);
    CHECK(s->services[0].serviceId == 1001);
    CHECK(s->services[0].name == "Service 1001");
    CHECK(s->services[0].provider == "Vidalizer");
    CHECK(s->services[0].serviceType == std::uint8_t{0x01});
    CHECK(s->services[1].name == "Service 1002");
    CHECK(std::string(serviceTypeName(0x0C)) == "data broadcast");
    CHECK_FALSE(parseSdtSection(makeNit(1))); // not an SDT
}

TEST_CASE("the analyzer keeps service names from the SDT actual, and labels PIDs with them")
{
    StreamSpec spec;
    spec.programs = {defaultProgram(1, 0x100), defaultProgram(2, 0x200)};
    spec.durationMs = 2000;
    Analyzer a;
    a.feed(flatten(makeStream(spec)));
    REQUIRE(a.services().size() == 2);
    CHECK(a.services().at(2).name == "Service 2");
    CHECK(describePid(0x201, a.programs(), a.networkPid(), &a.services()) == "H.264/AVC (prog 2 \"Service 2\")");
    CHECK(describePid(0x200, a.programs(), a.networkPid(), &a.services()) == "PMT 2 \"Service 2\"");
    CHECK(describePid(0x201, a.programs(), a.networkPid()) == "H.264/AVC (prog 2)"); // without services

    SUBCASE("with priority 3 off too")
    {
        AnalyzerOptions o;
        o.priority3 = Priority3Mode::Off;
        Analyzer b(o);
        b.feed(flatten(makeStream(spec)));
        CHECK(b.services().size() == 2);
    }
}

TEST_CASE("a data stream is named from its data_broadcast_id_descriptor")
{
    ElementaryStream mpe{0x90, 0x0848, {0x66, 0x02, 0x00, 0x05}};
    CHECK(describeStream(mpe) == "MPE (User private 0x90)");
    ElementaryStream carousel{0x0B, 0x0300, {0x52, 0x01, 0x10, 0x66, 0x02, 0x00, 0x07}}; // after another descriptor
    CHECK(describeStream(carousel).starts_with("DSM-CC object carousel"));
    ElementaryStream plain{0x1B, 0x0100, {}};
    CHECK(describeStream(plain) == "H.264/AVC");
}

TEST_CASE("private streams are named from their descriptors")
{
    // As in an Australian DVB-T multiplex: HbbTV AIT, teletext, AC-3 in PES private data.
    CHECK(describeStream({0x05, 0x0306, {0x6F, 0x03, 0x00, 0x10, 0x01}}) == "AIT (HbbTV) (Private sections)");
    CHECK(describeStream({0x06, 0x0304, {0x56, 0x05, 'e', 'n', 'g', 0x10, 0x88}}) == "Teletext (PES private data)");
    CHECK(describeStream({0x06, 0x0343, {0x0A, 0x04, 'e', 'n', 'g', 0x00, 0x6A, 0x01, 0x00}}) ==
          "AC-3 audio (PES private data)");
    CHECK(describeStream({0x06, 0x0400, {0x59, 0x08, 'e', 'n', 'g', 0x10, 0, 1, 0, 1}}) == "DVB subtitles (PES private data)");
    CHECK(describeStream({0x15, 0x0500, {0x05, 0x04, 'K', 'L', 'V', 'A'}}).starts_with("KLV metadata"));
    // A DVB descriptor wins over a registration seen first.
    CHECK(describeStream({0x06, 0x0600, {0x05, 0x04, 'C', 'U', 'E', 'I', 0x7A, 0x01, 0x00}}).starts_with("E-AC-3"));
    CHECK(describeStream({0x06, 0x0700, {}}) == "PES private data");
}

TEST_CASE("NIT: network name and a terrestrial delivery system")
{
    // As in a DVB-H capture: "Thomson", DVB-T 586 MHz, 8 MHz, QPSK, 2/3, guard 1/4, 8k,
    // time slicing and MPE-FEC used.
    const std::uint32_t freq = 586'000'000 / 10;
    Bytes s{0x40, 0xF0, 0x00, 0x00, 0x01, 0xC1 | (31 << 1), 0x00, 0x00, 0xF0, 9};
    const Bytes name = ascii("Thomson");
    s.insert(s.end(), {0x40, static_cast<std::uint8_t>(name.size())});
    s.insert(s.end(), name.begin(), name.end());
    s.insert(s.end(), {0xF0, 19, 0x00, 0x01, 0x00, 0x01, 0xF0, 13, 0x5A, 11, static_cast<std::uint8_t>(freq >> 24),
                       static_cast<std::uint8_t>(freq >> 16), static_cast<std::uint8_t>(freq >> 8),
                       static_cast<std::uint8_t>(freq), 0x13, 0x01, 0x3A, 0xFF, 0xFF, 0xFF, 0xFF});
    const auto nit = parseNitSection(finishSection(s));
    REQUIRE(nit);
    CHECK(nit->networkId == 1);
    CHECK(nit->version == 31);
    CHECK(nit->name == "Thomson");
    REQUIRE(nit->transportStreams.size() == 1);
    CHECK(nit->transportStreams[0].transportStreamId == 1);
    CHECK(nit->transportStreams[0].delivery ==
          "DVB-T 586.000 MHz, 8 MHz, QPSK, code rate 2/3, guard 1/4, 8k, time slicing, MPE-FEC");
}

TEST_CASE("satellite and cable delivery descriptors")
{
    // 12.61091 GHz H, 68.0 E, DVB-S2 8PSK, 27.5 Msym/s, FEC 3/4, roll-off 0.25
    const Bytes sat{0x01, 0x26, 0x10, 0x91, 0x06, 0x80, 0x80 | (0 << 5) | (1 << 3) | 0x04 | 0x02, 0x02, 0x75, 0x00, 0x03};
    CHECK(describeDeliveryDescriptor(0x43, sat) ==
          "DVB-S2 12.611 GHz H, 68.0°E, 8PSK, 27.500 Msym/s, FEC 3/4, roll-off 0.25");
    // 346 MHz, 256-QAM, 6.9 Msym/s, FEC not defined
    const Bytes cable{0x03, 0x46, 0x00, 0x00, 0xFF, 0xF2, 0x05, 0x00, 0x69, 0x00, 0x00};
    CHECK(describeDeliveryDescriptor(0x44, cable) == "DVB-C 346.0000 MHz, 256-QAM, 6.9000 Msym/s, FEC not defined");
    CHECK_FALSE(describeDeliveryDescriptor(0x48, cable)); // not a delivery descriptor
}

TEST_CASE("INT: platform, IP targets, stream location, time slicing and MPE-FEC")
{
    Bytes s{0x4C, 0xF0, 0x00, 0x01, 0x01, 0xC3, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00};
    const Bytes name = ascii("engDstv Mobile");
    s.insert(s.end(), {0xF0, static_cast<std::uint8_t>(2 + name.size()), 0x0C, static_cast<std::uint8_t>(name.size())});
    s.insert(s.end(), name.begin(), name.end());
    // target loop: target_IP_slash 232.0.3.1/32
    s.insert(s.end(), {0xF0, 7, 0x0F, 5, 232, 0, 3, 1, 32});
    // operational loop: IP/MAC_stream_location (service 1001, component 20) and
    // time_slice_fec_identifier (time slicing, RS FEC, 2048 kbit frame, burst 0x0F, 1024 kbit/s)
    s.insert(s.end(), {0xF0, 16, 0x13, 9, 0x00, 0x01, 0x00, 0x01, 0x00, 0x01, 0x03, 0xE9, 20, 0x77, 3, 0xA3, 0x0F, 0x60});
    const auto t = parseIntSection(finishSection(s));
    REQUIRE(t);
    CHECK(t->platformId == 1);
    CHECK(t->actionType == 1);
    CHECK(t->version == 1);
    CHECK(t->platformName == "Dstv Mobile");
    REQUIRE(t->entries.size() == 1);
    const IntEntry& e = t->entries[0];
    REQUIRE(e.targets.size() == 1);
    CHECK(e.targets[0] == "232.0.3.1/32");
    REQUIRE(e.location);
    CHECK(e.location->serviceId == 1001);
    CHECK(e.location->componentTag == 20);
    REQUIRE(e.timeSlice);
    CHECK(e.timeSlice->timeSlicing);
    CHECK(e.timeSlice->mpeFec == 1);
    CHECK(e.timeSlice->frameSizeKbits == 2048);
    CHECK(e.timeSlice->frameRows == 1024);
    CHECK(e.timeSlice->maxAverageRateKbps == 1024);
    CHECK(describeTimeSlice(*e.timeSlice) ==
          "time slicing, MPE-FEC RS(255,191,64), frame 2048 kbit/1024 rows, max burst 320 ms, max 1024 kbit/s");
}

TEST_CASE("Session hands every error occurrence to the GUI, not just alarm changes")
{
    StreamSpec spec;
    spec.programs = {defaultProgram()};
    spec.durationMs = 3000;
    auto packets = makeStream(spec);
    for (int ms : {500, 600, 700}) // three CC errors close together: one alarm, three errors
        packets.erase(packets.begin() + static_cast<std::ptrdiff_t>(findPacket(packets, 0x102, static_cast<std::size_t>(ms) * 4)));
    const auto path = std::filesystem::temp_directory_path() / "vidalizer_errors_test.ts";
    {
        const Bytes bytes = flatten(packets);
        std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char*>(bytes.data()),
                                                    static_cast<std::streamsize>(bytes.size()));
    }
    app::Session session;
    REQUIRE(session.startFile(path, {}));
    while (session.state() == app::SessionState::Running) std::this_thread::sleep_for(5ms);

    std::vector<CaptureClip> clips; // the GUI drains clips first: that mustn't drop errors
    session.drainClips(clips);
    std::vector<ErrorEvent> errors;
    session.drainErrors(errors);
    std::vector<AlarmEvent> alarms;
    session.drainAlarms(alarms);
    CHECK(errors.size() == 3);
    CHECK(alarms.size() == 2); // raised and cleared once
    CHECK(errors[0].indicator == Indicator::ContinuityCountError);
    errors.clear();
    session.drainErrors(errors);
    CHECK(errors.empty());
    CHECK(session.snapshot().services.size() == 1);
    std::error_code ec;
    std::filesystem::remove(path, ec);
}

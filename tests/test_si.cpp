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
        o.priority3 = false;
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

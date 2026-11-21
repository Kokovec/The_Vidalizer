#include "core/analyzer.h"
#include "core/capture.h"
#include "core/file_input.h"
#include "ts_builder.h"

#include <doctest/doctest.h>

#include <fstream>
#include <random>

using namespace vid;
using namespace vid::core;
using namespace vid::test;

namespace {

double sec(Time t) { return std::chrono::duration<double>(t).count(); }
constexpr std::size_t at(int ms) { return static_cast<std::size_t>(ms) * 4; } // 40 packets per 10 ms

// A fresh, empty directory under the system temp directory, removed afterwards.
struct TempDir {
    std::filesystem::path path;
    TempDir()
    {
        std::random_device rd;
        path = std::filesystem::temp_directory_path() / std::format("vidalizer_capture_{:08x}", rd());
        std::filesystem::remove_all(path);
    }
    ~TempDir()
    {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

std::vector<Packet> spts(int ms)
{
    StreamSpec spec;
    spec.programs = {defaultProgram()};
    spec.durationMs = ms;
    return makeStream(spec);
}

// Drops the first packet of `pid` at or after `ms`: a CC error on the next one.
void dropPacket(std::vector<Packet>& packets, Pid pid, int ms)
{
    packets.erase(packets.begin() + static_cast<std::ptrdiff_t>(findPacket(packets, pid, at(ms))));
}

// Marks the first packet of `pid` at or after `ms` as a key frame: PES start with
// random_access_indicator (the PCR packets of makeStream have an adaptation field).
void markKeyFrame(std::vector<Packet>& packets, Pid pid, int ms)
{
    Packet& p = packets[findPacket(packets, pid, at(ms))];
    REQUIRE((p[3] & 0x20) != 0);
    p[1] |= 0x40;
    p[5] |= 0x40;
}

// Analyzes `packets` with an ErrorCapture attached, the way Session wires it.
std::vector<CaptureClip> runCapture(const std::vector<Packet>& packets, CaptureOptions options,
                                    std::optional<Pid> videoPid = std::nullopt)
{
    Analyzer analyzer;
    ErrorCapture capture(std::move(options));
    std::vector<CaptureClip> clips;
    capture.setClipCallback([&](const CaptureClip& c) { clips.push_back(c); });
    if (videoPid) capture.setVideoPidFilter([=](Pid pid) { return pid == *videoPid; });
    analyzer.setPacketCallback([&](std::span<const std::uint8_t> p, Pid pid, Time t) { capture.onPacket(p, pid, t); });
    analyzer.setAlarmCallback([&](const AlarmEvent& e) { capture.onAlarm(e); });
    analyzer.feed(flatten(packets));
    capture.advance(analyzer.now());
    capture.finish();
    return clips;
}

} // namespace

TEST_CASE("an alarm captures 2 s before to 2 s after, and the clip still holds the error")
{
    TempDir dir;
    auto packets = spts(5000);
    dropPacket(packets, 0x102, 2500);

    const auto clips = runCapture(packets, {.directory = dir.path});
    REQUIRE(clips.size() == 1);
    const CaptureClip& c = clips[0];
    CHECK(c.error.empty());
    CHECK(c.complete);
    REQUIRE(c.alarms.size() == 1);
    CHECK(c.alarms[0].indicator == Indicator::ContinuityCountError);
    CHECK(c.alarms[0].pid == Pid{0x102});
    CHECK(sec(c.triggerTime) == doctest::Approx(2.5).epsilon(0.01));
    CHECK(sec(c.start) == doctest::Approx(0.5).epsilon(0.01));
    CHECK(sec(c.end) == doctest::Approx(4.5).epsilon(0.01));
    CHECK(c.packets == doctest::Approx(16000).epsilon(0.002)); // 4 s at 4000 packets/s
    CHECK(c.bytes == c.packets * 188);

    // The file is named after the alarm and holds exactly those packets.
    const std::string name = c.path.filename().string();
    CHECK(name.ends_with("_001_1.4-Continuity_count_error_PID0102.ts"));
    REQUIRE(std::filesystem::exists(c.path));
    CHECK(std::filesystem::file_size(c.path) == c.bytes);

    // Re-analyzed on its own, the clip shows the same error 2 s in, and nothing else.
    FileInput input;
    REQUIRE(input.open(c.path));
    Analyzer again;
    runFile(input, again);
    CHECK(again.programs().size() == 1);
    CHECK(again.indicator(Indicator::ContinuityCountError).count == 1);
    CHECK(again.indicator(Indicator::PatError).count == 0);
    REQUIRE(again.events().size() == 1);
    CHECK(sec(again.events().front().time) == doctest::Approx(2.0).epsilon(0.02));
}

TEST_CASE("alarms during a clip join it; a later alarm starts another, cut short by the end of input")
{
    TempDir dir;
    auto packets = spts(6000);
    dropPacket(packets, 0x102, 2000);
    dropPacket(packets, 0x101, 2500); // within the first clip
    dropPacket(packets, 0x102, 5000); // 0x102's alarm cleared at ~3 s, so this raises again

    CaptureOptions o{.directory = dir.path};
    o.sameAlarmHoldOff = Time{0}; // capture the repeat
    const auto clips = runCapture(packets, o);
    REQUIRE(clips.size() == 2);
    // Dropping a packet of the PCR PID also shifts its PCRs (2.4); only the CC alarms matter here.
    std::vector<AlarmEvent> cc;
    std::copy_if(clips[0].alarms.begin(), clips[0].alarms.end(), std::back_inserter(cc),
                 [](const AlarmEvent& e) { return e.indicator == Indicator::ContinuityCountError; });
    REQUIRE(cc.size() == 2);
    CHECK(cc[1].pid == Pid{0x101});
    CHECK(clips[0].complete);
    CHECK(sec(clips[0].end) == doctest::Approx(4.0).epsilon(0.01));

    CHECK(clips[1].alarms.size() == 1);
    CHECK_FALSE(clips[1].complete); // the stream ends 1 s after the trigger
    CHECK(sec(clips[1].start) == doctest::Approx(3.0).epsilon(0.01));
    CHECK(sec(clips[1].end) == doctest::Approx(6.0).epsilon(0.01));
    CHECK(clips[1].path.filename().string().find("_002_") != std::string::npos);
    CHECK(clips[0].path != clips[1].path);
}

TEST_CASE("a clip starts at the last video key frame before the pre-roll, within the lookback")
{
    TempDir dir;
    auto packets = spts(8000);
    markKeyFrame(packets, 0x101, 1000); // 0x101 is the H.264 PID of defaultProgram()
    markKeyFrame(packets, 0x101, 3000);
    markKeyFrame(packets, 0x101, 4000); // after the plain start (3.5 s): not used
    dropPacket(packets, 0x102, 5500);

    SUBCASE("extended back to 3.0 s")
    {
        const auto clips = runCapture(packets, {.directory = dir.path}, Pid{0x101});
        REQUIRE(clips.size() == 1);
        CHECK(clips[0].startsAtKeyFrame);
        CHECK(sec(clips[0].start) == doctest::Approx(3.0).epsilon(0.005));
        CHECK(sec(clips[0].end) == doctest::Approx(7.5).epsilon(0.005));
        // The clip's first video packet is the key frame.
        std::ifstream in(clips[0].path, std::ios::binary);
        Packet first{};
        bool found = false;
        while (in.read(reinterpret_cast<char*>(first.data()), 188))
            if (pidOf(first) == 0x101) {
                found = true;
                break;
            }
        REQUIRE(found);
        CHECK((first[5] & 0x40) != 0);
    }
    SUBCASE("too far back: the plain pre-roll")
    {
        CaptureOptions o{.directory = dir.path};
        o.keyFrameLookback = 400ms;
        const auto clips = runCapture(packets, o, Pid{0x101});
        REQUIRE(clips.size() == 1);
        CHECK_FALSE(clips[0].startsAtKeyFrame);
        CHECK(sec(clips[0].start) == doctest::Approx(3.5).epsilon(0.005));
    }
    SUBCASE("random-access points on other PIDs don't count")
    {
        const auto clips = runCapture(packets, {.directory = dir.path}, Pid{0x102});
        REQUIRE(clips.size() == 1);
        CHECK_FALSE(clips[0].startsAtKeyFrame);
    }
    SUBCASE("turned off")
    {
        CaptureOptions o{.directory = dir.path};
        o.startAtKeyFrame = false;
        const auto clips = runCapture(packets, o, Pid{0x101});
        REQUIRE(clips.size() == 1);
        CHECK(sec(clips[0].start) == doctest::Approx(3.5).epsilon(0.005));
    }
}

TEST_CASE("a recurring alarm is captured once per hold-off; other alarms still are")
{
    TempDir dir;
    auto packets = spts(12000);
    dropPacket(packets, 0x102, 1000);  // captured
    dropPacket(packets, 0x102, 5000);  // same alarm 4 s later: held off
    dropPacket(packets, 0x102, 8000);  // and again
    dropPacket(packets, 0x101, 9000);  // a different PID: captured
    dropPacket(packets, 0x102, 11500); // 10.5 s after the first: past a 10 s hold-off

    Analyzer analyzer;
    CaptureOptions o{.directory = dir.path};
    o.sameAlarmHoldOff = 10s;
    ErrorCapture capture(o);
    std::vector<CaptureClip> clips;
    capture.setClipCallback([&](const CaptureClip& c) { clips.push_back(c); });
    analyzer.setPacketCallback([&](std::span<const std::uint8_t> p, Pid pid, Time t) { capture.onPacket(p, pid, t); });
    analyzer.setAlarmCallback([&](const AlarmEvent& e) { capture.onAlarm(e); });
    analyzer.feed(flatten(packets));
    capture.finish();

    REQUIRE(clips.size() == 3);
    CHECK(clips[0].alarms.front().pid == Pid{0x102});
    CHECK(clips[1].alarms.front().pid == Pid{0x101});
    CHECK(clips[2].alarms.front().pid == Pid{0x102});
    CHECK(sec(clips[2].triggerTime) == doctest::Approx(11.5).epsilon(0.01));
    CHECK(capture.heldOff() == 2);
    CHECK(analyzer.indicator(Indicator::ContinuityCountError).count == 5); // all still reported as errors
}

TEST_CASE("the clip limit stops further captures")
{
    TempDir dir;
    auto packets = spts(6000);
    dropPacket(packets, 0x102, 1000);
    dropPacket(packets, 0x102, 5000);
    CaptureOptions o{.directory = dir.path, .maxClips = 1};
    o.sameAlarmHoldOff = Time{0};
    const auto clips = runCapture(packets, o);
    CHECK(clips.size() == 1);
}

TEST_CASE("a clip ends on time when a live input goes quiet")
{
    TempDir dir;
    ErrorCapture capture({.directory = dir.path});
    std::vector<CaptureClip> clips;
    capture.setClipCallback([&](const CaptureClip& c) { clips.push_back(c); });

    const auto packets = spts(1000);
    for (std::size_t i = 0; i < packets.size(); ++i)
        capture.onPacket(packets[i], pidOf(packets[i]), std::chrono::microseconds(i * 250)); // 4000 packets/s
    AlarmEvent e;
    e.transition = AlarmTransition::Raised;
    e.indicator = Indicator::PatError;
    e.pid = Pid{0};
    e.time = 1s;
    capture.onAlarm(e);
    CHECK(capture.recording());

    capture.advance(2900ms);
    CHECK(clips.empty());
    capture.advance(3s); // post-roll over, no packets needed
    REQUIRE(clips.size() == 1);
    CHECK(clips[0].complete);
    CHECK(clips[0].packets == packets.size()); // all of them: the pre-roll reaches back past the start
    CHECK_FALSE(capture.recording());
}

TEST_CASE("an unwritable directory is reported in the clip")
{
    TempDir dir;
    std::filesystem::create_directories(dir.path);
    const auto blocker = dir.path / "not_a_dir";
    std::ofstream(blocker) << "x"; // a file where the directory should be

    auto packets = spts(3000);
    dropPacket(packets, 0x102, 1000);
    const auto clips = runCapture(packets, {.directory = blocker});
    REQUIRE(clips.size() == 1);
    CHECK_FALSE(clips[0].error.empty());
}

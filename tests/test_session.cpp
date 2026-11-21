#include "app/session.h"
#include "ts_builder.h"

#include <doctest/doctest.h>

#include <fstream>
#include <thread>

using namespace vid;
using namespace std::chrono_literals;

namespace {

// Writes a synthetic stream to a temp file and removes it afterwards.
struct TempStream {
    std::filesystem::path path;

    explicit TempStream(const std::vector<test::Packet>& packets, const char* name)
        : path(std::filesystem::temp_directory_path() / name)
    {
        const test::Bytes bytes = test::flatten(packets);
        std::ofstream f(path, std::ios::binary);
        f.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    }
    ~TempStream()
    {
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }
};

bool waitWhileRunning(const app::Session& s, std::chrono::milliseconds timeout)
{
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (s.state() == app::SessionState::Running) {
        if (std::chrono::steady_clock::now() > deadline) return false;
        std::this_thread::sleep_for(5ms);
    }
    return true;
}

std::vector<test::Packet> streamWithOneCcError(int durationMs)
{
    test::StreamSpec spec;
    spec.programs = {test::defaultProgram()};
    spec.durationMs = durationMs;
    auto packets = test::makeStream(spec);
    packets.erase(packets.begin() + static_cast<std::ptrdiff_t>(test::findPacket(packets, 0x102, 2000)));
    return packets;
}

} // namespace

TEST_CASE("session analyzes a file on a worker thread")
{
    const TempStream file(streamWithOneCcError(5000), "vidalizer_session_test.ts");
    app::Session session;
    std::string error;
    REQUIRE(session.startFile(file.path, {}, {}, &error));
    REQUIRE(waitWhileRunning(session, 10s));
    CHECK(session.state() == app::SessionState::Finished);

    const app::Snapshot s = session.snapshot();
    CHECK(s.bytesRead == s.sourceSize);
    CHECK(s.totalPackets == 20000 - 1);
    CHECK(s.programs.size() == 1);
    CHECK(s.indicators[static_cast<std::size_t>(core::Indicator::ContinuityCountError)].count == 1);

    std::vector<core::AlarmEvent> alarms;
    session.drainAlarms(alarms);
    REQUIRE(alarms.size() == 2); // raise + clear
    CHECK(alarms[0].indicator == core::Indicator::ContinuityCountError);
    alarms.clear();
    session.drainAlarms(alarms);
    CHECK(alarms.empty()); // drained only once

    std::vector<app::BitrateSample> samples;
    session.drainBitrateSamples(samples);
    CHECK(samples.size() == 4); // at 1, 2, 3, 4 s of a 5 s stream
    REQUIRE_FALSE(samples.empty());
    CHECK(samples.back().total == doctest::Approx(4000.0 * 188 * 8).epsilon(0.02));
}

TEST_CASE("session: a real-time run can be stopped, and a new file restarts cleanly")
{
    const TempStream file(streamWithOneCcError(5000), "vidalizer_session_rt.ts");
    app::Session session;
    core::FileRunOptions realtime;
    realtime.realtime = true;
    REQUIRE(session.startFile(file.path, realtime));
    std::this_thread::sleep_for(300ms);
    CHECK(session.state() == app::SessionState::Running);
    const auto partial = session.snapshot();
    CHECK(partial.bytesRead < partial.sourceSize);

    const auto t0 = std::chrono::steady_clock::now();
    session.stop();
    const bool stoppedQuickly = std::chrono::steady_clock::now() - t0 < 500ms;
    CHECK(stoppedQuickly);
    CHECK(session.state() == app::SessionState::Stopped);

    REQUIRE(session.startFile(file.path, {}));
    REQUIRE(waitWhileRunning(session, 10s));
    CHECK(session.state() == app::SessionState::Finished);
    CHECK(session.snapshot().bytesRead == session.snapshot().sourceSize);
}

TEST_CASE("session reports a missing file")
{
    app::Session session;
    std::string error;
    CHECK_FALSE(session.startFile("does_not_exist.ts", {}, {}, &error));
    CHECK(session.state() == app::SessionState::Failed);
    CHECK_FALSE(error.empty());
}

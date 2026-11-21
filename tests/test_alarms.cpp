#include "core/alarm_log.h"
#include "core/analyzer.h"
#include "ts_builder.h"

#include <doctest/doctest.h>

using namespace vid::core;
using namespace vid::test;

namespace {

struct Result {
    std::vector<AlarmEvent> alarms;
    std::vector<ErrorEvent> errors;
    std::vector<ActiveAlarm> active;
};

Result runWithAlarms(const std::vector<Packet>& packets, AnalyzerOptions o = {})
{
    Result r;
    Analyzer a(o);
    a.setAlarmCallback([&](const AlarmEvent& e) { r.alarms.push_back(e); });
    a.setErrorCallback([&](const ErrorEvent& e) { r.errors.push_back(e); });
    a.feed(flatten(packets));
    r.active = a.activeAlarms();
    return r;
}

StreamSpec spts(int durationMs)
{
    StreamSpec s;
    s.programs = {defaultProgram()};
    s.durationMs = durationMs;
    return s;
}

double sec(Time t) { return std::chrono::duration<double>(t).count(); }

// Packet index at a given stream time in makeStream() output (40 packets per 10 ms).
constexpr std::size_t at(int ms) { return static_cast<std::size_t>(ms) * 4; }

// Replaces a PID's packets with null packets, then renumbers its CC so the gap
// isolates the timeout behaviour without also causing a CC error.
void nullOut(std::vector<Packet>& packets, Pid pid, std::size_t from, std::size_t to)
{
    for (std::size_t i = from; i < to && i < packets.size(); ++i)
        if (pidOf(packets[i]) == pid) packets[i] = makePacket(kNullPid, 0, Bytes(184, 0xFF));
    renumberCc(packets, pid);
}

} // namespace

TEST_CASE("clean stream raises no alarms")
{
    const Result r = runWithAlarms(makeStream(spts(3000)));
    CHECK(r.alarms.empty());
    CHECK(r.errors.empty());
    CHECK(r.active.empty());
}

TEST_CASE("a single CC error raises, then clears after the quiet period")
{
    auto packets = makeStream(spts(3000));
    packets.erase(packets.begin() + static_cast<std::ptrdiff_t>(findPacket(packets, 0x102, at(500))));

    const Result r = runWithAlarms(packets);
    REQUIRE(r.alarms.size() == 2);
    CHECK(r.errors.size() == 1);

    const AlarmEvent& raise = r.alarms[0];
    CHECK(raise.transition == AlarmTransition::Raised);
    CHECK(raise.indicator == Indicator::ContinuityCountError);
    CHECK(raise.pid == Pid{0x102});
    CHECK(sec(raise.time) == doctest::Approx(0.5).epsilon(0.02));

    const AlarmEvent& clear = r.alarms[1];
    CHECK(clear.transition == AlarmTransition::Cleared);
    CHECK(clear.errors == 1);
    CHECK(clear.raisedAt == raise.time);
    CHECK(sec(clear.time - clear.lastError) == doctest::Approx(1.0).epsilon(0.02)); // default hold time
    CHECK(r.active.empty());
}

TEST_CASE("a burst of CC errors is one alarm")
{
    auto packets = makeStream(spts(3000));
    for (int ms : {500, 600, 700})
        packets.erase(packets.begin() + static_cast<std::ptrdiff_t>(findPacket(packets, 0x102, at(ms))));

    const Result r = runWithAlarms(packets);
    CHECK(r.errors.size() == 3);
    REQUIRE(r.alarms.size() == 2);
    CHECK(r.alarms[1].transition == AlarmTransition::Cleared);
    CHECK(r.alarms[1].errors == 3);
    CHECK(sec(r.alarms[1].time) == doctest::Approx(1.7).epsilon(0.02)); // 1 s after the last error
}

TEST_CASE("a shorter hold time splits errors into separate alarms")
{
    auto packets = makeStream(spts(3000));
    for (int ms : {500, 1500})
        packets.erase(packets.begin() + static_cast<std::ptrdiff_t>(findPacket(packets, 0x102, at(ms))));
    AnalyzerOptions o;
    o.alarmClearDelay = 200ms;
    const Result r = runWithAlarms(packets, o);
    CHECK(r.alarms.size() == 4); // raise, clear, raise, clear
}

TEST_CASE("missing PAT: alarm stays raised until a PAT arrives")
{
    auto packets = makeStream(spts(3000));
    nullOut(packets, kPatPid, at(1000), at(2000)); // last PAT at 0.9 s, next at 2.0 s

    const Result r = runWithAlarms(packets);
    REQUIRE(r.alarms.size() == 2);
    CHECK(r.alarms[0].indicator == Indicator::PatError);
    CHECK(sec(r.alarms[0].time) == doctest::Approx(1.4).epsilon(0.02));
    CHECK(r.alarms[1].transition == AlarmTransition::Cleared);
    CHECK(sec(r.alarms[1].time) == doctest::Approx(2.0).epsilon(0.01));
    CHECK(r.alarms[1].errors == 2); // repeated at about 1.4 and 1.9 s
    CHECK(r.active.empty());
}

TEST_CASE("missing PID: one alarm for the whole outage, cleared when the PID returns")
{
    auto packets = makeStream(spts(10000));
    nullOut(packets, 0x102, at(1000), at(8000));
    AnalyzerOptions o;
    o.pidTimeout = 2s;

    const Result r = runWithAlarms(packets, o);
    REQUIRE(r.alarms.size() == 2);
    CHECK(r.alarms[0].indicator == Indicator::PidError);
    CHECK(r.alarms[0].pid == Pid{0x102});
    CHECK(sec(r.alarms[0].time) == doctest::Approx(3.0).epsilon(0.01));
    CHECK(r.alarms[1].errors == 3);
    CHECK(sec(r.alarms[1].time) == doctest::Approx(8.0).epsilon(0.01));
}

TEST_CASE("sync loss alarm clears when sync is regained")
{
    auto packets = makeStream(spts(3000));
    std::size_t i = at(1000);
    while (pidOf(packets[i]) != kNullPid || pidOf(packets[i + 1]) != kNullPid) ++i;
    packets[i][0] = 0x00;
    packets[i + 1][0] = 0x00;

    const Result r = runWithAlarms(packets);
    auto find = [&](Indicator ind, AlarmTransition t) {
        return std::count_if(r.alarms.begin(), r.alarms.end(),
                             [&](const AlarmEvent& e) { return e.indicator == ind && e.transition == t; });
    };
    CHECK(find(Indicator::TsSyncLoss, AlarmTransition::Raised) == 1);
    CHECK(find(Indicator::TsSyncLoss, AlarmTransition::Cleared) == 1);
    CHECK(find(Indicator::SyncByteError, AlarmTransition::Raised) == 1);
    CHECK(find(Indicator::SyncByteError, AlarmTransition::Cleared) == 1);
    CHECK(r.active.empty());
}

TEST_CASE("an alarm whose condition never ends is still active at the end")
{
    auto packets = makeStream(spts(3000));
    nullOut(packets, kPatPid, 0, packets.size());

    const Result r = runWithAlarms(packets);
    REQUIRE(r.alarms.size() == 1);
    CHECK(r.alarms[0].transition == AlarmTransition::Raised);
    REQUIRE(r.active.size() == 1);
    CHECK(r.active[0].indicator == Indicator::PatError);
    CHECK(r.active[0].errors >= 5);
}

TEST_CASE("JSON line format")
{
    AlarmEvent e;
    e.transition = AlarmTransition::Cleared;
    e.indicator = Indicator::ContinuityCountError;
    e.pid = 256;
    e.time = 8500ms;
    e.raisedAt = 7500ms;
    e.lastError = 7500ms;
    e.errors = 1;
    e.detail = "say \"hi\"\n";
    const auto wall = std::chrono::sys_days{std::chrono::year{2026} / 11 / 20} + 20h + 41min + 3s + 512ms;

    CHECK(toJsonLine(e, wall) ==
          R"({"wall":"2026-11-20T20:41:03.512Z","event":"clear","stream_time":8.500,"indicator":"1.4",)"
          R"("name":"Continuity_count_error","priority":1,"pid":256,"errors":1,"raised_at":7.500,)"
          R"("last_error":7.500,"duration":1.000,"detail":"say \"hi\"\n"})");

    e.transition = AlarmTransition::Raised;
    e.pid.reset();
    const std::string raise = toJsonLine(e, wall);
    CHECK(raise.find(R"("event":"raise")") != std::string::npos);
    CHECK(raise.find(R"("pid":null)") != std::string::npos);
    CHECK(raise.find("duration") == std::string::npos);
}

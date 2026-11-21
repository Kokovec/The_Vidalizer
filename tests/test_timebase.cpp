// Files without PCR: the time base comes from the TDT/TOT (or a given bitrate).
#include "core/analyzer.h"
#include "core/file_input.h"
#include "core/file_probe.h"
#include "ts_builder.h"

#include <doctest/doctest.h>

#include <fstream>
#include <random>

using namespace vid::core;
using namespace vid::test;

namespace {

struct TempFile {
    std::filesystem::path path;
    explicit TempFile(const std::vector<Packet>& packets)
    {
        std::random_device rd;
        path = std::filesystem::temp_directory_path() / std::format("vidalizer_timebase_{:08x}.ts", rd());
        const Bytes bytes = flatten(packets);
        std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char*>(bytes.data()),
                                                    static_cast<std::streamsize>(bytes.size()));
    }
    ~TempFile()
    {
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }
};

// 4000 packets/s (about 6 Mbit/s) with a TDT every 5 s; optionally without its PCRs.
std::vector<Packet> stream(int ms, bool withPcr, bool withTdt = true)
{
    StreamSpec s;
    s.programs = {defaultProgram()};
    s.durationMs = ms;
    s.dvbSi = withTdt;
    auto packets = makeStream(s);
    if (!withPcr)
        for (auto& p : packets)
            if ((p[3] & 0x20) && p[4] >= 7 && (p[5] & 0x10)) {
                p[5] &= static_cast<std::uint8_t>(~0x10);
                std::fill(p.begin() + 6, p.begin() + 12, std::uint8_t{0xFF});
            }
    return packets;
}

double analyzedSeconds(const std::filesystem::path& path, const FileTimeBase& tb)
{
    AnalyzerOptions o;
    o.clock = tb.clock;
    o.packetRate = tb.packetRate;
    Analyzer a(o);
    FileInput in;
    REQUIRE(in.open(path));
    runFile(in, a);
    return std::chrono::duration<double>(a.now()).count();
}

} // namespace

TEST_CASE("a file without PCR is timed from its TDT/TOT")
{
    const TempFile file(stream(21000, false)); // TDTs at 0, 5, 10, 15 and 20 s

    const auto probe = probeFile(file.path);
    REQUIRE(probe);
    CHECK_FALSE(probe->hasPcr);
    CHECK(probe->timeStamps == 5);
    CHECK(formatUtc(*probe->firstUtc) == "2023-11-18 12:00:00");
    CHECK(formatUtc(*probe->lastUtc) == "2023-11-18 12:00:20");
    REQUIRE(probe->packetRateFromUtc());
    CHECK(*probe->packetRateFromUtc() == doctest::Approx(4000).epsilon(0.001));

    const FileTimeBase tb = chooseFileTimeBase(file.path);
    CHECK(tb.clock == ClockSource::PacketRate);
    CHECK(tb.timingAvailable);
    CHECK(tb.description.find("estimated from TDT/TOT: 6.0") != std::string::npos);
    CHECK(analyzedSeconds(file.path, tb) == doctest::Approx(21.0).epsilon(0.002));
}

TEST_CASE("a file with PCR keeps the PCR clock; a given bitrate overrides it")
{
    const TempFile file(stream(6000, true));
    const FileTimeBase pcr = chooseFileTimeBase(file.path);
    CHECK(pcr.clock == ClockSource::Pcr);
    CHECK(pcr.description == "PCR");

    const FileTimeBase given = chooseFileTimeBase(file.path, 4000.0 * 188 * 8 / 2); // half the real rate
    CHECK(given.clock == ClockSource::PacketRate);
    CHECK(given.packetRate == doctest::Approx(2000));
    CHECK(analyzedSeconds(file.path, given) == doctest::Approx(12.0).epsilon(0.002)); // twice as long
}

TEST_CASE("a file with neither PCR nor TDT has no timing")
{
    const TempFile file(stream(3000, false, false));
    const FileTimeBase tb = chooseFileTimeBase(file.path);
    CHECK_FALSE(tb.timingAvailable);
    CHECK(tb.description.find("give a bitrate") != std::string::npos);
}

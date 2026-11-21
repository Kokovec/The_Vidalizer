#include "app/logging.h"
#include "core/analyzer.h"
#include "core/log.h"
#include "ts_builder.h"

#include <doctest/doctest.h>

#include <fstream>
#include <sstream>

using namespace vid;

namespace {

std::string readFile(const std::filesystem::path& p)
{
    std::ifstream f(p);
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

// Sets up logging into a fresh temp directory, and silences it again afterwards.
struct LoggingFixture {
    std::filesystem::path dir = std::filesystem::temp_directory_path() / "vidalizer_test_logs";
    std::filesystem::path file = dir / "test.log";

    LoggingFixture()
    {
        std::filesystem::remove_all(dir);
        logging::Options o;
        o.console = false;
        o.file = file;
        o.fileLevel = spdlog::level::debug;
        o.memoryLines = 100;
        logging::init(o);
    }
    ~LoggingFixture()
    {
        logging::shutdown();
        spdlog::set_level(spdlog::level::off);
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
};

} // namespace

TEST_CASE_FIXTURE(LoggingFixture, "messages reach the file and the in-memory buffer with logger names")
{
    spdlog::info("hello from app");
    core::coreLog()->debug("hello from core");
    spdlog::get("ui")->trace("below the configured level");
    spdlog::get("core")->flush();
    spdlog::get("app")->flush();

    CHECK(logging::currentLogFile() == file);
    const std::string text = readFile(file);
    CHECK(text.find("[info] [app]") != std::string::npos);
    CHECK(text.find("hello from app") != std::string::npos);
    CHECK(text.find("[debug] [core]") != std::string::npos);
    CHECK(text.find("below the configured level") == std::string::npos);

    const auto lines = logging::recentLines();
    REQUIRE(lines.size() == 2);
    CHECK(lines[0].logger == "app");
    CHECK(lines[0].text == "hello from app");
    CHECK(lines[1].logger == "core");
    CHECK(lines[1].level == spdlog::level::debug);
    CHECK(lines[1].time.size() == 12); // HH:MM:SS.mmm
}

TEST_CASE_FIXTURE(LoggingFixture, "the analyzer logs PSI and sync events to the core logger")
{
    test::StreamSpec spec;
    spec.programs = {test::defaultProgram()};
    spec.durationMs = 500;
    core::Analyzer a;
    a.feed(test::flatten(test::makeStream(spec)));

    std::vector<std::string> texts;
    for (const auto& l : logging::recentLines())
        if (l.logger == "core") texts.push_back(l.text);
    auto has = [&](std::string_view s) {
        return std::any_of(texts.begin(), texts.end(), [&](const std::string& t) { return t.find(s) != std::string::npos; });
    };
    CHECK(has("Sync acquired: 188-byte packets"));
    CHECK(has("PAT v0: TS id 1, 1 program(s)"));
    CHECK(has("PMT v0 for program 1 (PID 0x0100): PCR PID 0x0101, 2 stream(s)"));
    CHECK(has("Stream clock follows PCR on PID 0x0101"));
}

TEST_CASE("logging continues without a file that can't be opened")
{
    logging::Options o;
    o.console = false;
    o.file = std::filesystem::temp_directory_path() / "bad<>|dir" / "x.log"; // invalid characters on Windows
    o.memoryLines = 10;
    logging::init(o);
    CHECK_FALSE(logging::currentLogFile().has_value());
    const auto lines = logging::recentLines();
    REQUIRE(lines.size() == 1);
    CHECK(lines[0].level == spdlog::level::warn);
    logging::shutdown();
    spdlog::set_level(spdlog::level::off);
}

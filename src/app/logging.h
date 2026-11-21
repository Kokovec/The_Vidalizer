#pragma once
// Application diagnostic logging (not the TR 101 290 alarm log; see core/alarm_log.h).

#include <spdlog/spdlog.h>

#include <cstddef>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace vid::logging {

struct Options {
    bool console = true; // colored output on stderr
    spdlog::level::level_enum consoleLevel = spdlog::level::info;

    std::optional<std::filesystem::path> file; // rotating log file
    spdlog::level::level_enum fileLevel = spdlog::level::debug;
    std::size_t maxFileBytes = 5 * 1024 * 1024;
    std::size_t maxFiles = 3; // rotated copies kept: name.1.log ... name.N.log

    std::size_t memoryLines = 0; // in-memory ring buffer for an in-app viewer; 0 = off
};

// Creates the "app" (default), "ui" and "core" loggers sharing the configured sinks.
// If the log file can't be opened, logging continues without it and a warning is logged.
void init(const Options& options);

// Flushes and drops all loggers.
void shutdown();

// %LOCALAPPDATA%\The_Vidalizer\logs (falls back to the temp directory).
std::filesystem::path defaultLogDir();

// The log file actually in use, if any.
std::optional<std::filesystem::path> currentLogFile();

struct LogLine {
    spdlog::level::level_enum level = spdlog::level::info;
    std::string time;   // HH:MM:SS.mmm local time
    std::string logger; // "app", "ui", "core"
    std::string text;
};

// The most recent lines from the in-memory buffer (empty if memoryLines == 0).
std::vector<LogLine> recentLines(std::size_t limit = 0);

} // namespace vid::logging

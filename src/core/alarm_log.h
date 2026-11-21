#pragma once

#include "core/tr101290.h"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>

namespace vid::core {

// One JSON object per line, e.g.
// {"wall":"2026-11-20T20:41:03.512Z","event":"raise","stream_time":7.519,"indicator":"1.4",
//  "name":"Continuity_count_error","priority":1,"pid":256,"errors":1,"detail":"expected CC 14, got 8"}
// Clear lines add "raised_at", "last_error" and "duration" (stream seconds).
std::string toJsonLine(const AlarmEvent& event, std::chrono::system_clock::time_point wall);

// Appends alarm transitions to a JSON-lines file, flushing each line.
class AlarmLogWriter {
public:
    bool open(const std::filesystem::path& path, std::string* error = nullptr);
    void write(const AlarmEvent& event);
    bool isOpen() const { return file_.is_open(); }

private:
    std::ofstream file_;
};

} // namespace vid::core

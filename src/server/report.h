#pragma once
// Plain-text reports of a probe, as it stands when asked for (no UI code):
//   stream   - the stream's make-up: input, programs and services, PIDs, PCR
//   tr101290 - every indicator's error count, last error and status, active alarms
//   alarms   - active alarms, the alarm history (raise/clear), errors by indicator and PID
// Built from the same JSON the API serves (snapshot, buffered events), so a report
// shows what the web UI shows.

#include "server/json.h"

#include <chrono>
#include <optional>
#include <string>
#include <string_view>

namespace vid::server {

enum class ReportKind { Stream, Tr101290, Alarms };
std::optional<ReportKind> reportKindFromName(std::string_view name); // "stream", "tr101290", "alarms"
const char* reportKindName(ReportKind k);

struct ReportInput {
    Json summary;  // ProbeManager::summary
    Json snapshot; // ProbeManager::snapshot
    Json indicators; // indicatorTable()
    Json alarms;   // buffered alarm transitions, oldest first (alarms only)
    Json errors;   // buffered errors, oldest first (alarms only)
    std::chrono::system_clock::time_point exportedAt = std::chrono::system_clock::now();
};

std::string makeReport(ReportKind kind, const ReportInput& in);

// "vidalizer_<probe>_<kind>_20261123-153012.txt": the probe name made file-safe.
std::string reportFileName(ReportKind kind, const std::string& probeName, std::chrono::system_clock::time_point when);

} // namespace vid::server

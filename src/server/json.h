#pragma once
// JSON views of the analysis state for the HTTP/WebSocket API (no UI code).
// Times are seconds of stream time (doubles); PIDs are numbers.

#include "app/session.h"

#include <nlohmann/json.hpp>

#include <filesystem>
#include <string>

namespace vid::server {

using Json = nlohmann::json;

double seconds(core::Time t);
std::string utf8(const std::filesystem::path& p);
std::filesystem::path pathFromUtf8(const std::string& s);

Json toJson(const app::Snapshot& s);
Json toJson(const core::AlarmEvent& a);
Json toJson(const core::ErrorEvent& e);
Json toJson(const app::BitrateSample& b);
Json toJson(const core::CaptureClip& c);
Json toJson(const core::CueEvent& c);

// The indicators in order: id ("1.1"), name, priority (4 = PES checks). Snapshot
// "indicators" arrays use the same order.
Json indicatorTable();

} // namespace vid::server

#include "core/alarm_log.h"

#include <format>
#include <string_view>

namespace vid::core {

namespace {

double seconds(Time t) { return std::chrono::duration<double>(t).count(); }

void appendJsonString(std::string& out, std::string_view s)
{
    out += '"';
    for (char c : s) {
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (static_cast<unsigned char>(c) < 0x20)
                out += std::format("\\u{:04x}", static_cast<unsigned>(c));
            else
                out += c;
        }
    }
    out += '"';
}

} // namespace

std::string toJsonLine(const AlarmEvent& e, std::chrono::system_clock::time_point wall)
{
    const auto& ind = info(e.indicator);
    const bool raised = e.transition == AlarmTransition::Raised;

    std::string out = std::format(R"({{"wall":"{:%FT%T}Z","event":"{}","stream_time":{:.3f},"indicator":"{}","name":"{}","priority":{},)",
                                  std::chrono::floor<std::chrono::milliseconds>(wall), raised ? "raise" : "clear",
                                  seconds(e.time), ind.id, ind.name, ind.priority);
    out += e.pid ? std::format(R"("pid":{},)", *e.pid) : std::string(R"("pid":null,)");
    out += std::format(R"("errors":{},)", e.errors);
    if (!raised)
        out += std::format(R"("raised_at":{:.3f},"last_error":{:.3f},"duration":{:.3f},)", seconds(e.raisedAt),
                           seconds(e.lastError), seconds(e.time - e.raisedAt));
    out += R"("detail":)";
    appendJsonString(out, e.detail);
    out += '}';
    return out;
}

bool AlarmLogWriter::open(const std::filesystem::path& path, std::string* error)
{
    file_.open(path, std::ios::out | std::ios::app);
    if (!file_) {
        if (error) *error = "cannot open log file " + path.string();
        return false;
    }
    return true;
}

void AlarmLogWriter::write(const AlarmEvent& event)
{
    file_ << toJsonLine(event, std::chrono::system_clock::now()) << '\n';
    file_.flush();
}

} // namespace vid::core

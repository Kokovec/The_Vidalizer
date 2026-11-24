#include "server/report.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <ctime>
#include <format>
#include <map>
#include <set>
#include <vector>

namespace vid::server {

namespace {

// ---- formatting -----------------------------------------------------------------

std::string streamTime(double s)
{
    if (!std::isfinite(s) || s < 0) s = 0;
    const auto ms = static_cast<long long>(std::llround(s * 1000));
    return std::format("{:02}:{:02}:{:02}.{:03}", ms / 3'600'000, ms / 60'000 % 60, ms / 1000 % 60, ms % 1000);
}

std::string bitrate(double bps)
{
    if (!(bps > 0)) return "0 bit/s";
    if (bps >= 1e6) return std::format("{:.3f} Mbit/s", bps / 1e6);
    if (bps >= 1e3) return std::format("{:.1f} kbit/s", bps / 1e3);
    return std::format("{:.0f} bit/s", bps);
}

std::string pidText(const Json& pid) { return pid.is_number() ? std::format("0x{:04X}", pid.get<unsigned>()) : ""; }

std::string count(std::uint64_t n) // 1,234,567
{
    std::string s = std::to_string(n);
    for (int i = static_cast<int>(s.size()) - 3; i > 0; i -= 3) s.insert(static_cast<std::size_t>(i), ",");
    return s;
}

std::string localTime(std::chrono::system_clock::time_point t)
{
    const std::time_t tt = std::chrono::system_clock::to_time_t(t);
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &tt);
#else
    localtime_r(&tt, &tm);
#endif
    char buf[32];
    std::strftime(buf, sizeof buf, "%Y-%m-%d %H:%M:%S", &tm);
    return buf;
}

std::string str(const Json& j, const char* key)
{
    const auto it = j.find(key);
    return it != j.end() && it->is_string() ? it->get<std::string>() : std::string();
}

double num(const Json& j, const char* key, double fallback = 0)
{
    const auto it = j.find(key);
    return it != j.end() && it->is_number() ? it->get<double>() : fallback;
}

std::uint64_t u64(const Json& j, const char* key)
{
    const auto it = j.find(key);
    return it != j.end() && it->is_number() ? it->get<std::uint64_t>() : 0;
}

// Display width of UTF-8 text: code points (service names may hold non-ASCII).
std::size_t width(std::string_view s)
{
    return static_cast<std::size_t>(std::count_if(s.begin(), s.end(), [](char c) { return (static_cast<unsigned char>(c) & 0xC0) != 0x80; }));
}

// A text table: columns sized to their widest cell; numbers right-aligned.
struct Table {
    std::vector<std::string> head;
    std::vector<bool> right; // per column
    std::vector<std::vector<std::string>> rows;

    std::string render(const std::string& indent = "  ") const
    {
        std::vector<std::size_t> w(head.size());
        for (std::size_t c = 0; c < head.size(); ++c) w[c] = width(head[c]);
        for (const auto& r : rows)
            for (std::size_t c = 0; c < r.size() && c < w.size(); ++c) w[c] = std::max(w[c], width(r[c]));
        auto line = [&](const std::vector<std::string>& cells) {
            std::string out = indent;
            for (std::size_t c = 0; c < head.size(); ++c) {
                const std::string& cell = c < cells.size() ? cells[c] : std::string();
                const std::string pad(w[c] - std::min(w[c], width(cell)), ' ');
                const bool last = c + 1 == head.size();
                out += right[c] ? pad + cell : (last ? cell : cell + pad);
                if (!last) out += "  ";
            }
            while (!out.empty() && out.back() == ' ') out.pop_back();
            return out + "\n";
        };
        std::string out = line(head);
        std::vector<std::string> rule;
        for (std::size_t c = 0; c < head.size(); ++c) rule.emplace_back(w[c], '-');
        out += line(rule);
        for (const auto& r : rows) out += line(r);
        return out;
    }
};

std::string section(const std::string& title) { return "\n" + title + "\n" + std::string(width(title), '-') + "\n"; }

std::string field(const std::string& name, const std::string& value)
{
    return std::format("{:<14}: {}\n", name, value);
}

// ---- shared parts -----------------------------------------------------------------

const char* titleOf(ReportKind k)
{
    switch (k) {
    case ReportKind::Stream: return "Stream information";
    case ReportKind::Tr101290: return "TR 101 290 results";
    case ReportKind::Alarms: return "Alarms";
    }
    return "";
}

std::string header(ReportKind kind, const ReportInput& in)
{
    const Json& sum = in.summary;
    const Json& s = in.snapshot;
    const Json& config = sum.contains("config") ? sum["config"] : Json::object();
    const std::string title = std::string("The Vidalizer - ") + titleOf(kind);
    std::string out = title + "\n" + std::string(width(title), '=') + "\n";
    out += field("Probe", std::format("{} (id {})", str(config, "name"), str(sum, "id")));
    out += field("Source", str(config, "source")); // passphrase already masked
    out += field("Exported", localTime(in.exportedAt) + " (local time)");
    std::string state = str(s, "state");
    if (const auto run = u64(s, "run")) state += std::format(", run {}", run);
    if (const auto started = static_cast<std::int64_t>(num(sum, "startedAt")); started > 0)
        state += ", started " + localTime(std::chrono::system_clock::time_point(std::chrono::milliseconds(started)));
    out += field("State", state);
    const std::string base = str(s, "timeBase");
    out += field("Stream time", streamTime(num(s, "elapsed")) + " (time base: " + (base.empty() ? "none" : base) + ")");
    if (str(s, "state") == "Running") out += "\nThe analysis was still running: this is the state at the time of export.\n";
    return out;
}

// Indicator id -> {name, priority}
struct IndicatorRef {
    std::string name;
    int priority = 0;
};

std::map<std::string, IndicatorRef> indicatorMap(const Json& table)
{
    std::map<std::string, IndicatorRef> m;
    for (const auto& i : table) m[str(i, "id")] = {str(i, "name"), static_cast<int>(num(i, "priority"))};
    return m;
}

std::string indicatorLabel(const std::map<std::string, IndicatorRef>& m, const std::string& id)
{
    const auto it = m.find(id);
    return it == m.end() ? id : id + " " + it->second.name;
}

// ---- reports -----------------------------------------------------------------------

std::string streamReport(const ReportInput& in)
{
    const Json& s = in.snapshot;
    std::string out = header(ReportKind::Stream, in);

    out += section("Transport stream");
    out += field("Sync", s.value("inSync", false) ? std::format("in sync, {}-byte packets", u64(s, "packetSize")) : "no sync");
    if (s.contains("tsid") && s["tsid"].is_number()) out += field("TS id", std::to_string(s["tsid"].get<int>()));
    if (s.contains("dvbNetwork") && s["dvbNetwork"].is_object())
        out += field("Network", std::format("\"{}\" (network id {})", str(s["dvbNetwork"], "name"), u64(s["dvbNetwork"], "networkId")));
    const double elapsed = num(s, "elapsed");
    const auto packets = u64(s, "totalPackets");
    out += field("Packets", count(packets));
    out += field("Average", bitrate(elapsed > 0 ? static_cast<double>(packets) * 188 * 8 / elapsed : 0));
    if (str(s, "state") == "Running") out += field("Bitrate now", bitrate(num(s, "bitrate")));
    out += field("SI standard", str(s, "siStandard") + (str(s, "siEvidence").empty() ? "" : " (" + str(s, "siEvidence") + ")"));
    if (s.contains("clockPid")) out += field("Clock PID", pidText(s["clockPid"]));

    if (const Json& n = s.value("network", Json()); n.is_object()) {
        out += section("Network input (UDP/RTP)");
        out += field("Sender", str(n, "sender").empty() ? "(nothing received)" : str(n, "sender"));
        out += field("Encapsulation", str(n, "encapsulation"));
        out += field("Datagrams", std::format("{} ({} TS packets each)", count(u64(n, "datagrams")), u64(n, "tsPacketsPerDatagram")));
        out += field("Max gap", std::format("{:.1f} ms (last 1 s), {:.1f} ms overall", num(n, "maxGapRecent") * 1000, num(n, "maxGap") * 1000));
        if (const Json& r = n.value("rtp", Json()); r.is_object())
            out += field("RTP", std::format("lost {}, duplicates {}, out of order {}, restarts {}", count(u64(r, "lost")),
                                            count(u64(r, "duplicates")), count(u64(r, "outOfOrder")), count(u64(r, "resets"))));
    }
    if (const Json& r = s.value("srt", Json()); r.is_object()) {
        out += section("Network input (SRT)");
        out += field("Mode / state", str(r, "mode") + ", " + str(r, "state") + (str(r, "peer").empty() ? "" : " (" + str(r, "peer") + ")"));
        out += field("Connections", count(u64(r, "connections")));
        out += field("Packets", std::format("received {}, lost {}, retransmitted {}, dropped {}", count(u64(r, "packetsReceived")),
                                            count(u64(r, "packetsLost")), count(u64(r, "packetsRetransmitted")), count(u64(r, "packetsDropped"))));
        out += field("RTT / latency", std::format("{:.1f} ms / {} ms", num(r, "rttMs"), u64(r, "latencyMs")));
        out += field("Encryption", str(r, "keyState").empty() ? "none" : str(r, "keyState"));
        if (!str(r, "lastError").empty()) out += field("Last error", str(r, "lastError"));
    }

    const Json& programs = s.value("programs", Json::array());
    out += section(std::format("Programs ({})", programs.size()));
    for (const auto& p : programs) {
        std::string line = std::format("Program {}", u64(p, "number"));
        if (const Json& sv = p.value("service", Json()); sv.is_object()) {
            line += " \"" + str(sv, "name") + "\"";
            if (!str(sv, "provider").empty()) line += " (" + str(sv, "provider") + ")";
            if (!str(sv, "typeName").empty()) line += ", " + str(sv, "typeName");
        }
        out += "\n  " + line + "\n";
        if (const Json& pmt = p.value("pmt", Json()); pmt.is_object()) {
            out += std::format("    PMT {} v{}, PCR {}\n", pidText(p["pmtPid"]), u64(pmt, "version"), pidText(pmt["pcrPid"]));
            Table t{{"PID", "Type", "Content"}, {false, false, false}, {}};
            for (const auto& es : pmt.value("streams", Json::array()))
                t.rows.push_back({pidText(es["pid"]), std::format("0x{:02X}", u64(es, "streamType")), str(es, "description")});
            out += t.render("    ");
        } else {
            out += std::format("    PMT {} not received\n", pidText(p["pmtPid"]));
        }
    }

    const Json& pids = s.value("pids", Json::array());
    out += section(std::format("PIDs ({})", pids.size()));
    Table t{{"PID", "Packets", "Average", "%", "CC", "TEI", "Scrambled", "CRC", "Content"},
            {false, true, true, true, true, true, true, true, false},
            {}};
    for (const auto& p : pids) {
        const auto n = u64(p, "packets");
        auto zeroBlank = [](std::uint64_t v) { return v ? count(v) : std::string(); };
        t.rows.push_back({pidText(p["pid"]), count(n), bitrate(elapsed > 0 ? static_cast<double>(n) * 188 * 8 / elapsed : 0),
                          std::format("{:.2f}", packets ? 100.0 * static_cast<double>(n) / static_cast<double>(packets) : 0.0),
                          zeroBlank(u64(p, "ccErrors")), zeroBlank(u64(p, "transportErrors")),
                          zeroBlank(u64(p, "scrambledPackets")), zeroBlank(u64(p, "crcErrors")), str(p, "description")});
    }
    out += t.render();

    Table pcr{{"PID", "PCRs", "Max interval", "Accuracy"}, {false, true, true, false}, {}};
    for (const auto& p : pids) {
        const Json& c = p.value("pcr", Json());
        if (!c.is_object()) continue;
        const Json& acc = c.value("accuracyNs", Json());
        pcr.rows.push_back({pidText(p["pid"]), count(u64(c, "count")), std::format("{:.1f} ms", num(c, "maxInterval") * 1000),
                            acc.is_number() ? std::format("within {:.0f} ns", acc.get<double>()) : "not measured (VBR or too few PCRs)"});
    }
    if (!pcr.rows.empty()) out += section("PCR") + pcr.render();

    // Content checks: what the decoders see.
    const Json& content = s.value("content", Json());
    if (content.is_object() && content.value("active", false)) {
        out += section("Content (decoded pictures and sound)");
        Table v{{"PID", "Codec", "Size", "Pictures", "Mean luma", "Now", "Captions"}, {false, false, false, true, true, false, false}, {}};
        const Json& shown = s.value("video", Json());
        for (const auto& c : content.value("video", Json::array())) {
            std::string now = c.value("black", false) ? std::format("black {:.1f} s", num(c, "blackFor"))
                              : num(c, "stillFor") >= 1.0 ? std::format("unchanged {:.1f} s", num(c, "stillFor"))
                                                          : "moving";
            const Json& cc = c.value("captions", Json());
            std::string captions = cc.value("cea608", false) && cc.value("cea708", false) ? "CEA-608/708"
                                   : cc.value("cea608", false)                           ? "CEA-608"
                                   : cc.value("cea708", false)                           ? "CEA-708"
                                                                                         : "none";
            if (c.contains("captionsAgo") && c["captionsAgo"].is_number() && num(c, "captionsAgo") >= 1.0)
                captions += std::format(" (last {:.0f} s ago)", num(c, "captionsAgo"));
            std::string codec, size;
            if (shown.is_object() && shown.value("pid", Json()) == c["pid"]) {
                codec = str(shown, "codec");
                size = std::format("{}x{}", u64(shown, "width"), u64(shown, "height"));
            }
            v.rows.push_back({pidText(c["pid"]), codec, size, count(u64(c, "pictures")), std::format("{:.0f}", num(c, "luma")), now, captions});
        }
        if (!v.rows.empty()) out += v.render();
        Table a{{"PID", "Coding", "Layout", "Measured", "Momentary", "Short-term", "Integrated", "Clipped"},
                {false, false, false, true, true, true, true, true},
                {}};
        auto lufs = [](const Json& l, const char* key) {
            const Json& x = l.value(key, Json());
            return x.is_number() ? std::format("{:.1f} LUFS", x.get<double>()) : std::string("-");
        };
        const Json& audio = s.value("audio", Json());
        for (const auto& c : audio.is_object() ? audio.value("pids", Json::array()) : Json::array()) {
            const Json& l = c.value("loudness", Json::object());
            a.rows.push_back({pidText(c["pid"]), str(c, "coding"), str(c, "layout"), std::format("{:.1f} s", num(c, "seconds")),
                              lufs(l, "momentary"), lufs(l, "shortTerm"), lufs(l, "integrated"), count(u64(c, "clipped"))});
        }
        if (!a.rows.empty()) out += "\n" + a.render();
        const Json& o = content.value("options", Json::object());
        out += std::format("\nLoudness target {:.0f} LUFS +/- {:.0f} LU over {:.0f} s (C.4). Integrated loudness is gated\n"
                           "(BS.1770-4) since the analysis started.\n",
                           num(o, "loudnessTarget"), num(o, "loudnessTolerance"), num(o, "loudnessWindow"));
    }
    return out;
}

std::string trReport(const ReportInput& in)
{
    const Json& s = in.snapshot;
    std::string out = header(ReportKind::Tr101290, in);
    const auto refs = indicatorMap(in.indicators);
    const Json& activeList = s.value("activeAlarms", Json::array());
    std::set<std::string> active; // indicators with an active alarm (on any PID)
    for (const auto& a : activeList) active.insert(str(a, "indicator"));
    const Json& stats = s.value("indicators", Json::array());
    const bool p3 = s.value("priority3Active", false);
    const bool anyPcr = std::any_of(s["pids"].begin(), s["pids"].end(), [](const Json& p) { return p.contains("pcr"); });
    const bool pcrMeasured = std::any_of(s["pids"].begin(), s["pids"].end(), [](const Json& p) {
        return p.contains("pcr") && p["pcr"]["accuracyNs"].is_number();
    });

    const char* titles[] = {"Priority 1", "Priority 2", "Priority 3 (DVB SI)", "PES checks (not TR 101 290)",
                            "Content checks (decoded pictures and sound; not TR 101 290)"};
    std::uint64_t totals[5] = {};
    const Json& content = s.value("content", Json::object());
    const bool contentOn = content.value("active", false);
    std::string body;
    for (int pr = 1; pr <= 5; ++pr) {
        body += section(titles[pr - 1]);
        if (pr == 3 && !p3)
            body += std::format("  Not checked: {} ({}{}).\n",
                                str(s, "priority3") == "off" ? "Priority 3 is off" : "the stream isn't DVB", str(s, "siStandard"),
                                str(s, "siEvidence").empty() ? "" : ", " + str(s, "siEvidence"));
        if (pr == 5 && !contentOn) body += std::format("  Not checked: {}.\n", str(content, "note").empty() ? "off" : str(content, "note"));
        Table t{{"Id", "Indicator", "Errors", "Last error", "Status"}, {false, false, true, true, false}, {}};
        for (std::size_t i = 0; i < in.indicators.size(); ++i) {
            const Json& info = in.indicators[i];
            if (static_cast<int>(num(info, "priority")) != pr) continue;
            const std::string id = str(info, "id");
            const auto n = i < stats.size() ? u64(stats[i], "count") : 0;
            const Json& last = i < stats.size() ? stats[i].value("last", Json()) : Json();
            totals[pr - 1] += n;
            std::string status = active.contains(id) ? "ALARM ACTIVE" : n ? "errors earlier" : "OK";
            if (pr == 3 && !p3 && !n) status = "not checked";
            if (pr == 5 && !contentOn && !n) status = "not checked";
            if (id == "2.4" && !n && !pcrMeasured) status = anyPcr ? "not measured (VBR)" : "n/a (no PCR)";
            t.rows.push_back({id, str(info, "name"), count(n), last.is_number() ? streamTime(last.get<double>()) : "", status});
        }
        body += t.render();
    }

    out += section("Summary");
    out += field("Priority 1", count(totals[0]) + " errors");
    out += field("Priority 2", count(totals[1]) + " errors");
    out += field("Priority 3", p3 ? count(totals[2]) + " errors" : "not checked");
    out += field("PES checks", count(totals[3]) + " errors");
    out += field("Content checks", contentOn || totals[4] ? count(totals[4]) + " errors" : "not checked");
    out += field("Active alarms", std::to_string(activeList.size()));
    out += body;

    if (!activeList.empty()) {
        out += section(std::format("Active alarms ({})", activeList.size()));
        Table t{{"Indicator", "PID", "Since", "Errors", "Detail"}, {false, false, true, true, false}, {}};
        for (const auto& a : s["activeAlarms"])
            t.rows.push_back({indicatorLabel(refs, str(a, "indicator")), pidText(a["pid"]), streamTime(num(a, "raisedAt")),
                              count(u64(a, "errors")), str(a, "detail")});
        out += t.render();
    }
    out += "\nTimes are stream time since the analysis started. Status: ALARM ACTIVE (at the time of export), errors earlier\n"
           "(the alarm has cleared), OK (no errors).\n";
    return out;
}

std::string alarmsReport(const ReportInput& in)
{
    const Json& s = in.snapshot;
    std::string out = header(ReportKind::Alarms, in);
    const auto refs = indicatorMap(in.indicators);

    const Json& active = s.value("activeAlarms", Json::array());
    out += section(std::format("Active alarms ({})", active.size()));
    if (active.empty()) out += "  none\n";
    else {
        Table t{{"Indicator", "PID", "Since", "Errors", "Detail"}, {false, false, true, true, false}, {}};
        for (const auto& a : active)
            t.rows.push_back({indicatorLabel(refs, str(a, "indicator")), pidText(a["pid"]), streamTime(num(a, "raisedAt")),
                              count(u64(a, "errors")), str(a, "detail")});
        out += t.render();
    }

    // Errors by indicator and PID: how many, first and last, the latest detail.
    struct Group {
        std::uint64_t n = 0;
        double first = 0, last = 0;
        std::string detail;
    };
    std::map<std::pair<std::string, long>, Group> groups;
    for (const auto& e : in.errors) {
        const long pid = e["pid"].is_number() ? e["pid"].get<long>() : -1;
        Group& g = groups[{str(e, "indicator"), pid}];
        const double t = num(e, "time");
        if (g.n++ == 0) g.first = t;
        g.last = t;
        g.detail = str(e, "detail");
    }
    out += section(std::format("Errors by indicator and PID ({} errors)", count(in.errors.size())));
    if (groups.empty()) out += "  none\n";
    else {
        Table t{{"Indicator", "PID", "Count", "First", "Last", "Latest detail"}, {false, false, true, true, true, false}, {}};
        for (const auto& [key, g] : groups)
            t.rows.push_back({indicatorLabel(refs, key.first), key.second >= 0 ? pidText(Json(key.second)) : "", count(g.n),
                              streamTime(g.first), streamTime(g.last), g.detail});
        out += t.render();
    }

    out += section(std::format("Alarm history ({} transitions)", count(in.alarms.size())));
    if (in.alarms.empty()) out += "  none\n";
    else {
        Table t{{"Time", "Event", "Indicator", "PID", "Detail"}, {true, false, false, false, false}, {}};
        for (const auto& a : in.alarms) {
            const bool raised = str(a, "transition") == "raised";
            t.rows.push_back({streamTime(num(a, "time")), raised ? "RAISE" : "CLEAR", indicatorLabel(refs, str(a, "indicator")),
                              pidText(a["pid"]),
                              raised ? str(a, "detail")
                                     : std::format("{} error{} over {:.3f} s", count(u64(a, "errors")), u64(a, "errors") == 1 ? "" : "s",
                                                   num(a, "time") - num(a, "raisedAt"))});
        }
        out += t.render();
    }
    out += "\nTimes are stream time since the analysis started. The server keeps the latest 2,000 alarm transitions and\n"
           "20,000 errors per run; the counts in the TR 101 290 report are complete.\n";
    return out;
}

} // namespace

std::optional<ReportKind> reportKindFromName(std::string_view name)
{
    if (name == "stream") return ReportKind::Stream;
    if (name == "tr101290") return ReportKind::Tr101290;
    if (name == "alarms") return ReportKind::Alarms;
    return std::nullopt;
}

const char* reportKindName(ReportKind k)
{
    switch (k) {
    case ReportKind::Stream: return "stream";
    case ReportKind::Tr101290: return "tr101290";
    case ReportKind::Alarms: return "alarms";
    }
    return "";
}

std::string makeReport(ReportKind kind, const ReportInput& in)
{
    switch (kind) {
    case ReportKind::Stream: return streamReport(in);
    case ReportKind::Tr101290: return trReport(in);
    case ReportKind::Alarms: return alarmsReport(in);
    }
    return {};
}

std::string reportFileName(ReportKind kind, const std::string& probeName, std::chrono::system_clock::time_point when)
{
    std::string safe;
    for (const char c : probeName) {
        const auto u = static_cast<unsigned char>(c);
        safe += (u < 0x80 && (std::isalnum(u) || c == '-' || c == '_')) ? c : '_'; // ASCII: a plain download header
    }
    if (safe.empty()) safe = "probe";
    const std::string stamp = localTime(when); // "2026-11-23 15:30:12"
    std::string compact;
    for (const char c : stamp) {
        if (c == ' ') compact += '-';
        else if (c != ':' && c != '-') compact += c;
    }
    return std::format("vidalizer_{}_{}_{}.txt", safe, reportKindName(kind), compact);
}

} // namespace vid::server

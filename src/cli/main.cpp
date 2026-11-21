// vidalizer-cli: analyze a TS file and print a text report.
#include "app/logging.h"
#include "core/alarm_log.h"
#include "core/analyzer.h"
#include "core/file_input.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>

using namespace vid::core;

namespace {

void usage()
{
    std::puts("usage: vidalizer-cli [options] <file.ts>\n"
              "  --realtime        pace reading at the stream's PCR rate\n"
              "  --log FILE        append alarm raise/clear events to FILE as JSON lines\n"
              "  --quiet           don't print alarms live while analyzing\n"
              "  --events N        after the report, list the first N individual errors (default 0)\n"
              "  -v, -vv           diagnostic messages on stderr: info, or debug (default: warnings)\n"
              "  --diag-log FILE   also write diagnostic messages (debug level) to FILE");
}

double seconds(Time t) { return std::chrono::duration<double>(t).count(); }

void printAlarm(const AlarmEvent& e)
{
    const bool raised = e.transition == AlarmTransition::Raised;
    std::printf("%10.3f s  %-5s %s %-22s", seconds(e.time), raised ? "RAISE" : "CLEAR", info(e.indicator).id,
                info(e.indicator).name);
    if (e.pid) std::printf(" PID 0x%04X", *e.pid);
    if (raised)
        std::printf("  %s\n", e.detail.c_str());
    else
        std::printf("  (%llu error%s over %.3f s)\n", static_cast<unsigned long long>(e.errors),
                    e.errors == 1 ? "" : "s", seconds(e.time - e.raisedAt));
    std::fflush(stdout);
}

std::string pidLabel(const Analyzer& a, Pid pid)
{
    if (pid == kPatPid) return "PAT";
    if (pid == kNullPid) return "null";
    if (a.networkPid() == pid) return "NIT";
    switch (pid) { // well-known DVB SI PIDs (not parsed yet)
    case 0x0001: return "CAT";
    case 0x0010: return "NIT (DVB)";
    case 0x0011: return "SDT/BAT (DVB)";
    case 0x0012: return "EIT (DVB)";
    case 0x0014: return "TDT/TOT (DVB)";
    default: break;
    }
    for (const auto& [num, prog] : a.programs()) {
        if (prog.pmtPid == pid) return "PMT " + std::to_string(num);
        if (!prog.pmt) continue;
        for (const auto& es : prog.pmt->streams)
            if (es.pid == pid) return std::string(streamTypeName(es.streamType)) + " (prog " + std::to_string(num) + ")";
        if (prog.pmt->pcrPid == pid) return "PCR (prog " + std::to_string(num) + ")";
    }
    return "";
}

void printReport(const Analyzer& a, std::size_t maxEvents)
{
    std::printf("Packet size   : %zu\n", a.packetSize());
    std::printf("Packets       : %llu\n", static_cast<unsigned long long>(a.totalPackets()));
    std::printf("Duration      : %.3f s (stream time)\n", seconds(a.now()));
    if (a.now() > Time{0})
        std::printf("Avg bitrate   : %.3f Mbit/s\n",
                    static_cast<double>(a.totalPackets()) * 188 * 8 / seconds(a.now()) / 1e6);
    if (a.bytesSkipped()) std::printf("Bytes skipped : %llu (while hunting for sync)\n",
                                      static_cast<unsigned long long>(a.bytesSkipped()));
    if (auto id = a.transportStreamId()) std::printf("TS id         : %u\n", *id);
    if (auto pid = a.clockPid()) std::printf("Clock PID     : 0x%04X\n", *pid);

    std::printf("\nPrograms (%zu)\n", a.programs().size());
    for (const auto& [num, prog] : a.programs()) {
        std::printf("  Program %u  PMT 0x%04X", num, prog.pmtPid);
        if (!prog.pmt) {
            std::puts("  (PMT not received)");
            continue;
        }
        std::printf("  PCR 0x%04X  v%u\n", prog.pmt->pcrPid, prog.pmt->version);
        for (const auto& es : prog.pmt->streams)
            std::printf("    0x%04X  type 0x%02X  %s\n", es.pid, es.streamType, streamTypeName(es.streamType));
    }

    std::printf("\nPIDs (%zu)\n", a.pids().size());
    std::printf("  %-6s %10s %8s %6s %6s %6s %5s  %s\n", "PID", "packets", "kbit/s", "CC", "TEI", "scrmb", "CRC",
                "content");
    for (const auto& [pid, s] : a.pids()) {
        std::printf("  0x%04X %10llu %8.1f %6llu %6llu %6llu %5llu  %s\n", pid,
                    static_cast<unsigned long long>(s.packets), s.bitrate / 1000.0,
                    static_cast<unsigned long long>(s.ccErrors), static_cast<unsigned long long>(s.transportErrors),
                    static_cast<unsigned long long>(s.scrambledPackets), static_cast<unsigned long long>(s.crcErrors),
                    pidLabel(a, pid).c_str());
    }

    std::puts("\nTR 101 290 Priority 1");
    for (std::size_t i = 0; i < kIndicatorCount; ++i) {
        const auto ind = static_cast<Indicator>(i);
        const auto& st = a.indicator(ind);
        std::printf("  %s %-24s %8llu  %s\n", info(ind).id, info(ind).name,
                    static_cast<unsigned long long>(st.count), st.count ? "FAIL" : "ok");
    }

    const auto active = a.activeAlarms();
    if (!active.empty()) {
        std::printf("\nAlarms still active at end (%zu)\n", active.size());
        for (const auto& al : active) {
            std::printf("  %s %-22s", info(al.indicator).id, info(al.indicator).name);
            if (al.pid) std::printf(" PID 0x%04X", *al.pid);
            std::printf("  since %.3f s, %llu errors  %s\n", seconds(al.raisedAt),
                        static_cast<unsigned long long>(al.errors), al.detail.c_str());
        }
    }

    if (maxEvents && !a.events().empty()) {
        std::printf("\nEvents (first %zu of %zu)\n", std::min(maxEvents, a.events().size()), a.events().size());
        std::size_t n = 0;
        for (const auto& e : a.events()) {
            if (n++ == maxEvents) break;
            std::printf("  %10.3f s  %s %-22s", seconds(e.time), info(e.indicator).id, info(e.indicator).name);
            if (e.pid) std::printf(" PID 0x%04X", *e.pid);
            std::printf("  %s\n", e.detail.c_str());
        }
    }
}

} // namespace

int main(int argc, char** argv)
{
    FileRunOptions runOptions;
    std::size_t maxEvents = 0;
    bool quiet = false;
    const char* logPath = nullptr;
    const char* path = nullptr;
    vid::logging::Options logOptions;
    logOptions.consoleLevel = spdlog::level::warn;

    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (arg == "-v") {
            logOptions.consoleLevel = spdlog::level::info;
        } else if (arg == "-vv") {
            logOptions.consoleLevel = spdlog::level::debug;
        } else if (arg == "--diag-log" && i + 1 < argc) {
            logOptions.file = argv[++i];
        } else if (arg == "--realtime") {
            runOptions.realtime = true;
        } else if (arg == "--quiet") {
            quiet = true;
        } else if (arg == "--log" && i + 1 < argc) {
            logPath = argv[++i];
        } else if (arg == "--events" && i + 1 < argc) {
            maxEvents = std::strtoul(argv[++i], nullptr, 10);
        } else if (arg == "-h" || arg == "--help") {
            usage();
            return 0;
        } else if (!path && !arg.starts_with("-")) {
            path = argv[i];
        } else {
            usage();
            return 2;
        }
    }
    if (!path) {
        usage();
        return 2;
    }

    vid::logging::init(logOptions);
    spdlog::debug("vidalizer-cli {} ({} build)", VIDALIZER_VERSION, VIDALIZER_BUILD_TYPE);

    FileInput input;
    std::string error;
    if (!input.open(path, &error)) return 1; // already logged as an error

    AlarmLogWriter log;
    if (logPath && !log.open(logPath, &error)) {
        std::fprintf(stderr, "%s\n", error.c_str());
        return 1;
    }

    Analyzer analyzer;
    analyzer.setAlarmCallback([&](const AlarmEvent& e) {
        if (!quiet) printAlarm(e);
        if (log.isOpen()) log.write(e);
    });
    if (!quiet) std::puts("Alarms:");
    runFile(input, analyzer, runOptions);
    if (!quiet) std::puts("");
    printReport(analyzer, maxEvents);
    vid::logging::shutdown();
    return 0;
}

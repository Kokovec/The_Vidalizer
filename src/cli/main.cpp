// vidalizer-cli: analyze a TS file and print a text report.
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
    std::puts("usage: vidalizer-cli [--realtime] [--events N] <file.ts>\n"
              "  --realtime   pace reading at the stream's PCR rate\n"
              "  --events N   print up to N error events (default 20)");
}

double seconds(Time t) { return std::chrono::duration<double>(t).count(); }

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
    std::size_t maxEvents = 20;
    const char* path = nullptr;

    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (arg == "--realtime") {
            runOptions.realtime = true;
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

    FileInput input;
    std::string error;
    if (!input.open(path, &error)) {
        std::fprintf(stderr, "%s\n", error.c_str());
        return 1;
    }

    Analyzer analyzer;
    runFile(input, analyzer, runOptions);
    printReport(analyzer, maxEvents);
    return 0;
}

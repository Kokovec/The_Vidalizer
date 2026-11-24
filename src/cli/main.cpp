// vidalizer-cli: analyze a TS file or a UDP/RTP/SRT stream and print a text report.
#include "app/logging.h"
#include "core/alarm_log.h"
#include "core/analyzer.h"
#include "core/capture.h"
#include "core/describe.h"
#include "core/file_input.h"
#include "core/file_probe.h"
#include "core/srt_input.h"
#include "core/udp_input.h"
#include "video/content.h"

#include <algorithm>
#include <atomic>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <format>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>

using namespace vid::core;

namespace {

std::atomic<bool> g_stop{false};
extern "C" void onSignal(int) { g_stop = true; }

void usage()
{
    std::puts("usage: vidalizer-cli [options] <file.ts | udp://... | rtp://... | srt://...>\n"
              "  Input\n"
              "    file.ts                          a TS file (188- or 204-byte packets)\n"
              "    udp://[source@]address:port      UDP, plain or RTP (auto-detected)\n"
              "    rtp://[source@]address:port      RTP\n"
              "      options: ?iface=LOCAL_IP  &encap=auto|udp|rtp  &buffer=BYTES\n"
              "      e.g. udp://239.1.1.1:1234?iface=192.168.1.10   rtp://10.0.0.5@232.1.1.1:5004\n"
              "           udp://:1234 (unicast, any local address)\n"
              "    srt://host:port                  SRT caller (connects to a listener)\n"
              "    srt://[bind_ip]:port             SRT listener (waits for a caller)\n"
              "      options: ?mode=caller|listener  &streamid=ID  &passphrase=SECRET  &pbkeylen=16|24|32\n"
              "               &latency=MS  &adapter=LOCAL_IP  &timeout=MS (connect timeout)\n"
              "      e.g. srt://10.0.0.5:9000?streamid=live/feed1   srt://:9000?passphrase=0123456789\n"
              "  Options\n"
              "    --realtime        files: pace reading at the stream's PCR rate\n"
              "    --bitrate BPS     files: time from packet position at this bitrate (bit/s) instead of PCR;\n"
              "                      without it, files with no PCR use the rate between their TDT/TOT\n"
              "    --duration S      stop after S seconds (network inputs run until Ctrl+C otherwise)\n"
              "    --log FILE        append alarm raise/clear events to FILE as JSON lines\n"
              "    --p3 MODE         TR 101 290 Priority 3 (DVB SI: NIT/SDT/EIT/TDT): auto (default: only\n"
              "                      while the stream carries DVB SI), on or off. --no-p3 = --p3 off\n"
              "    --capture DIR     on each alarm raised, save 2 s before to 2 s after as a .ts clip in DIR\n"
              "                      (from the last video key frame up to 8 s earlier, so the video plays)\n"
              "    --content         content checks (C.1-C.5): black and frozen pictures, silence, loudness,\n"
              "                      captions that stop. Decodes every video and audio stream; network inputs\n"
              "                      and --realtime files only\n"
              "    --loudness-target LUFS   C.4 target (default -23, EBU R128; ATSC A/85: -24)\n"
              "    --quiet           don't print alarms live while analyzing\n"
              "    --events N        after the report, list the first N individual errors (default 0)\n"
              "    --interfaces      list network interfaces and exit\n"
              "    -v, -vv           diagnostic messages on stderr: info, or debug (default: warnings)\n"
              "    --diag-log FILE   also write diagnostic messages (debug level) to FILE");
}

double seconds(Time t) { return std::chrono::duration<double>(t).count(); }

void printNetwork(const UdpStats& n)
{
    std::printf("Local port    : %u\n", n.localPort);
    std::printf("Sender        : %s\n", n.sender.empty() ? "(nothing received)" : n.sender.c_str());
    std::printf("Encapsulation : %s\n", encapsulationName(n.detected));
    std::printf("Datagrams     : %llu (%zu TS packets in the last)\n", static_cast<unsigned long long>(n.datagrams),
                n.tsPacketsPerDatagram);
    if (n.nonTsDatagrams) std::printf("Non-TS        : %llu datagrams\n", static_cast<unsigned long long>(n.nonTsDatagrams));
    std::printf("Max gap       : %.1f ms\n", seconds(n.maxGap) * 1000);
    if (n.detected == Encapsulation::Rtp) {
        std::printf("RTP           : PT %u, SSRC 0x%08X, %llu packets\n", n.rtpPayloadType.value_or(0),
                    n.rtpSsrc.value_or(0), static_cast<unsigned long long>(n.rtpPackets));
        std::printf("RTP errors    : %llu lost, %llu out of order, %llu duplicates, %llu restarts, %llu invalid\n",
                    static_cast<unsigned long long>(n.rtpLost), static_cast<unsigned long long>(n.rtpOutOfOrder),
                    static_cast<unsigned long long>(n.rtpDuplicates), static_cast<unsigned long long>(n.rtpResets),
                    static_cast<unsigned long long>(n.rtpInvalid));
    }
    std::puts("");
}

void printSrt(const SrtStats& s)
{
    std::printf("SRT mode      : %s%s\n", srtModeName(s.mode),
                s.mode == SrtMode::Listener ? std::format(" (local port {})", s.localPort).c_str() : "");
    std::printf("State         : %s\n", srtStateName(s.state));
    std::printf("Peer          : %s\n", s.peer.empty() ? "(never connected)" : s.peer.c_str());
    if (!s.streamId.empty()) std::printf("Stream ID     : %s\n", s.streamId.c_str());
    std::printf("Connections   : %llu (%llu disconnects, %llu failed attempts)\n",
                static_cast<unsigned long long>(s.connections), static_cast<unsigned long long>(s.disconnects),
                static_cast<unsigned long long>(s.failedAttempts));
    if (!s.lastError.empty()) std::printf("Last error    : %s\n", s.lastError.c_str());
    if (!s.keyState.empty())
        std::printf("Encryption    : %s%s\n", s.keyState.c_str(),
                    s.encrypted ? std::format(", AES-{}", s.keyLength * 8).c_str() : "");
    std::printf("Messages      : %llu (%zu TS packets in the last)\n", static_cast<unsigned long long>(s.messages),
                s.tsPacketsPerMessage);
    if (s.nonTsMessages) std::printf("Non-TS        : %llu messages\n", static_cast<unsigned long long>(s.nonTsMessages));
    std::printf("SRT packets   : %llu received, %llu lost, %llu retransmitted, %llu dropped (too late), %llu undecrypted\n",
                static_cast<unsigned long long>(s.packetsReceived), static_cast<unsigned long long>(s.packetsLost),
                static_cast<unsigned long long>(s.packetsRetransmitted), static_cast<unsigned long long>(s.packetsDropped),
                static_cast<unsigned long long>(s.packetsUndecrypted));
    if (s.state == SrtConnectionState::Connected)
        std::printf("Link          : RTT %.1f ms, latency %d ms, buffer %d ms, bandwidth %.1f Mbit/s\n", s.rttMs,
                    s.latencyMs, s.receiveBufferMs, s.bandwidthMbps);
    std::printf("Max gap       : %.1f ms\n", seconds(s.maxGap) * 1000);
    std::puts("");
}

void printAlarm(const AlarmEvent& e)
{
    const bool raised = e.transition == AlarmTransition::Raised;
    std::printf("%10.3f s  %-5s %-4s %-34s", seconds(e.time), raised ? "RAISE" : "CLEAR", info(e.indicator).id,
                info(e.indicator).name);
    if (e.pid) std::printf(" PID 0x%04X", *e.pid);
    if (raised)
        std::printf("  %s\n", e.detail.c_str());
    else
        std::printf("  (%llu error%s over %.3f s)\n", static_cast<unsigned long long>(e.errors),
                    e.errors == 1 ? "" : "s", seconds(e.time - e.raisedAt));
    std::fflush(stdout);
}

void printContent(const vid::video::ContentStatus& c)
{
    using namespace vid::video;
    for (const auto& v : c.video) {
        std::printf("  Video 0x%04X  %s %dx%d, %llu pictures analysed", v.pid, codecName(v.decoder.codec), v.decoder.width,
                    v.decoder.height, static_cast<unsigned long long>(v.pictures));
        if (v.pictures) std::printf(", last: mean luma %.0f%s", v.luma, v.black ? " (black)" : "");
        if (v.captions)
            std::printf(", captions %s", v.captions == (kCaptions608 | kCaptions708) ? "CEA-608/708"
                                         : v.captions == kCaptions608                ? "CEA-608"
                                                                                     : "CEA-708");
        else
            std::printf(", no captions");
        std::puts("");
    }
    for (const auto& a : c.audio) {
        const auto& l = a.levels;
        std::printf("  Audio 0x%04X  %s", a.pid, audioCodingName(a.coding));
        if (!a.decoder.layout.empty()) std::printf(" %s", a.decoder.layout.c_str());
        if (a.decoder.sampleRate) std::printf(" %d Hz", a.decoder.sampleRate);
        std::printf(", %.1f s measured", l.seconds);
        if (l.integrated)
            std::printf(", integrated %.1f LUFS", *l.integrated);
        else if (l.seconds > 0)
            std::printf(", silent (no loudness)");
        if (l.clipped) std::printf(", %llu samples clipped", static_cast<unsigned long long>(l.clipped));
        std::puts("");
    }
}

void printReport(const Analyzer& a, std::size_t maxEvents, const std::string& timeBase,
                 const vid::video::ContentStatus* content, const std::string& contentNote)
{
    std::printf("Packet size   : %zu\n", a.packetSize());
    std::printf("Time base     : %s\n", timeBase.c_str());
    std::printf("Packets       : %llu\n", static_cast<unsigned long long>(a.totalPackets()));
    if (a.transportErrorPackets())
        std::printf("  with TEI    : %llu (header untrusted: not counted towards any PID)\n",
                    static_cast<unsigned long long>(a.transportErrorPackets()));
    std::printf("Duration      : %.3f s (stream time)\n", seconds(a.elapsed()));
    if (a.elapsed() > Time{0})
        std::printf("Avg bitrate   : %.3f Mbit/s\n",
                    static_cast<double>(a.totalPackets()) * 188 * 8 / seconds(a.elapsed()) / 1e6);
    if (a.bytesSkipped()) std::printf("Bytes skipped : %llu (while hunting for sync)\n",
                                      static_cast<unsigned long long>(a.bytesSkipped()));
    if (auto id = a.transportStreamId()) std::printf("TS id         : %u\n", *id);
    if (const auto& net = a.network()) {
        std::printf("Network       : \"%s\" (network id %u, NIT v%u)\n", net->name.c_str(), net->networkId, net->version);
        const auto tsid = a.transportStreamId();
        for (const auto& [id, ts] : net->transportStreams)
            if (!ts.delivery.empty() && (!tsid || id == *tsid))
                std::printf("Delivery      : %s\n", ts.delivery.c_str());
    }
    if (auto pid = a.clockPid()) std::printf("Clock PID     : 0x%04X\n", *pid);
    std::printf("SI standard   : %s (%s)\n", siStandardName(a.siStandard()), a.siStandardEvidence().c_str());

    std::printf("\nPrograms (%zu)\n", a.programs().size());
    for (const auto& [num, prog] : a.programs()) {
        std::printf("  Program %u", num);
        if (auto svc = a.services().find(num); svc != a.services().end()) {
            const SdtService& s = svc->second;
            std::printf("  \"%s\"", s.name.c_str());
            if (!s.provider.empty()) std::printf(" (%s)", s.provider.c_str());
            if (s.serviceType) std::printf(", %s", serviceTypeName(*s.serviceType));
        }
        std::printf("\n    PMT 0x%04X", prog.pmtPid);
        if (!prog.pmt) {
            std::puts("  (PMT not received)");
            continue;
        }
        std::printf("  PCR 0x%04X  v%u\n", prog.pmt->pcrPid, prog.pmt->version);
        for (const auto& es : prog.pmt->streams)
            std::printf("    0x%04X  type 0x%02X  %s\n", es.pid, es.streamType, describeStream(es).c_str());
    }

    for (const auto& t : a.ipMacTables()) {
        std::printf("\nIP/MAC notification (INT) on PID 0x%04X: platform 0x%06X", t.pid, t.platformId);
        if (!t.platformName.empty()) std::printf(" \"%s\"", t.platformName.c_str());
        if (!t.providerName.empty() && t.providerName != t.platformName) std::printf(" (%s)", t.providerName.c_str());
        std::printf(", v%u, %zu entries\n", t.version, t.entries.size());
        for (const auto& e : t.entries) {
            std::string targets;
            for (const auto& tg : e.targets) targets += (targets.empty() ? "" : ", ") + tg;
            std::printf("  %-22s", targets.c_str());
            if (e.location) {
                std::printf(" -> service %u", e.location->serviceId);
                if (auto svc = a.services().find(e.location->serviceId); svc != a.services().end())
                    std::printf(" \"%s\"", svc->second.name.c_str());
                std::printf(", component %u", e.location->componentTag);
            }
            if (e.timeSlice) std::printf("; %s", describeTimeSlice(*e.timeSlice).c_str());
            std::puts("");
        }
    }

    std::printf("\nPIDs (%zu)\n", a.pids().size());
    std::printf("  %-6s %10s %8s %6s %6s %6s %5s  %s\n", "PID", "packets", "avg kb/s", "CC", "TEI", "scrmb", "CRC",
                "content");
    for (const auto& [pid, s] : a.pids()) {
        std::printf("  0x%04X %10llu %8.1f %6llu %6llu %6llu %5llu  %s\n", pid,
                    static_cast<unsigned long long>(s.packets),
                    a.elapsed() > Time{0} ? static_cast<double>(s.packets) * 188 * 8 / seconds(a.elapsed()) / 1000.0 : 0.0,
                    static_cast<unsigned long long>(s.ccErrors), static_cast<unsigned long long>(s.transportErrors),
                    static_cast<unsigned long long>(s.scrambledPackets), static_cast<unsigned long long>(s.crcErrors),
                    describePid(pid, a.programs(), a.networkPid(), &a.services()).c_str());
    }

    // PCR PIDs: interval and accuracy (2.3, 2.4).
    bool anyPcr = false;
    for (const auto& [pid, s] : a.pids()) {
        if (s.pcrIntervalMax == Time{0}) continue;
        if (!anyPcr) std::puts("\nPCR");
        anyPcr = true;
        std::printf("  0x%04X  max interval %.1f ms", pid, seconds(s.pcrIntervalMax) * 1000);
        if (s.pcrAccuracyNs)
            std::printf(", accuracy within %.0f ns%s\n", *s.pcrAccuracyNs, s.pcrConstantRate ? "" : " (now variable-bitrate)");
        else if (s.pcrIntervalMax > std::chrono::milliseconds(100)) // the 1 s fit needs 10 PCRs
            std::puts(", accuracy not measured (too few PCRs a second)");
        else
            std::puts(", accuracy not measured (variable bitrate)");
    }

    for (int priority = 1; priority <= kContentChecks; ++priority) {
        if (priority == kContentChecks && !content) {
            std::printf("\nContent checks: not run (%s)\n", contentNote.c_str());
            continue;
        }
        if (priority == 3 && a.options().priority3 == Priority3Mode::Off) {
            std::puts("\nTR 101 290 Priority 3: not checked (--p3 off)");
            continue;
        }
        if (priority == 3 && !a.priority3Active()) {
            const SiStandard s = a.siStandard();
            const std::string why = s == SiStandard::None      ? "the stream carries no DVB SI (" + a.siStandardEvidence() + ")"
                                    : s == SiStandard::Unknown ? std::string("not yet known whether the stream is DVB")
                                                               : std::format("the stream is {}, not DVB", siStandardName(s));
            std::printf("\nTR 101 290 Priority 3: not checked: %s (--p3 on checks it anyway)\n", why.c_str());
            continue;
        }
        if (priority == kPesChecks)
            std::puts("\nPES checks (not TR 101 290)");
        else if (priority == kContentChecks)
            std::puts("\nContent checks (decoded pictures and sound; not TR 101 290)");
        else
            std::printf("\nTR 101 290 Priority %d%s\n", priority, priority == 3 ? " (DVB SI)" : "");
        for (std::size_t i = 0; i < kIndicatorCount; ++i) {
            const auto ind = static_cast<Indicator>(i);
            if (info(ind).priority != priority) continue;
            const auto& st = a.indicator(ind);
            std::printf("  %-5s %-34s %8llu  %s\n", info(ind).id, info(ind).name,
                        static_cast<unsigned long long>(st.count), st.count ? "FAIL" : "ok");
        }
        if (priority == kContentChecks) printContent(*content);
    }

    if (a.cueCount()) {
        std::printf("\nSCTE 35: %llu cue messages", static_cast<unsigned long long>(a.cueCount()));
        std::size_t heartbeats = 0;
        for (const auto& c : a.cues()) heartbeats += c.info && c.info->commandType == 0x00;
        if (heartbeats) std::printf(" (of the last %zu, %zu splice_null)", a.cues().size(), heartbeats);
        std::puts("");
    }

    const auto active = a.activeAlarms();
    if (!active.empty()) {
        std::printf("\nAlarms still active at end (%zu)\n", active.size());
        for (const auto& al : active) {
            std::printf("  %-5s %-34s", info(al.indicator).id, info(al.indicator).name);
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
            std::printf("  %10.3f s  %-4s %-34s", seconds(e.time), info(e.indicator).id, info(e.indicator).name);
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
    std::optional<double> duration;
    bool quiet = false;
    const char* logPath = nullptr;
    const char* captureDir = nullptr;
    Priority3Mode p3 = Priority3Mode::Auto;
    std::optional<double> bitrate;
    bool contentChecks = false;
    vid::video::ContentOptions contentOptions;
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
        } else if (arg == "--content") {
            contentChecks = true;
        } else if (arg == "--loudness-target" && i + 1 < argc) {
            contentOptions.loudnessTarget = std::strtod(argv[++i], nullptr);
        } else if (arg == "--quiet") {
            quiet = true;
        } else if (arg == "--log" && i + 1 < argc) {
            logPath = argv[++i];
        } else if (arg == "--bitrate" && i + 1 < argc) {
            bitrate = std::strtod(argv[++i], nullptr);
        } else if (arg == "--no-p3") {
            p3 = Priority3Mode::Off;
        } else if (arg == "--p3" && i + 1 < argc) {
            const std::string_view m = argv[++i];
            if (m == "auto") p3 = Priority3Mode::Auto;
            else if (m == "on") p3 = Priority3Mode::On;
            else if (m == "off") p3 = Priority3Mode::Off;
            else {
                std::fprintf(stderr, "--p3: expected auto, on or off, not \"%s\"\n", argv[i]);
                return 2;
            }
        } else if (arg == "--capture" && i + 1 < argc) {
            captureDir = argv[++i];
        } else if (arg == "--events" && i + 1 < argc) {
            maxEvents = std::strtoul(argv[++i], nullptr, 10);
        } else if (arg == "--duration" && i + 1 < argc) {
            duration = std::strtod(argv[++i], nullptr);
        } else if (arg == "--interfaces") {
            for (const auto& nic : listIpv4Interfaces()) std::printf("%-16s %s\n", nic.address.c_str(), nic.name.c_str());
            return 0;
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
    std::signal(SIGINT, onSignal); // Ctrl+C stops the analysis and still prints the report

    std::string error;
    AlarmLogWriter log;
    if (logPath && !log.open(logPath, &error)) {
        std::fprintf(stderr, "%s\n", error.c_str());
        return 1;
    }

    const bool srt = looksLikeSrtUrl(path);
    const bool udp = looksLikeUdpUrl(path);
    const bool network = udp || srt;
    std::optional<UdpEndpoint> endpoint;
    std::optional<SrtEndpoint> srtEndpoint;
    if (udp) {
        endpoint = parseUdpUrl(path, &error);
        if (!endpoint) {
            std::fprintf(stderr, "%s: %s\n", path, error.c_str());
            return 2;
        }
    } else if (srt) {
        srtEndpoint = parseSrtUrl(path, &error);
        if (!srtEndpoint) {
            std::fprintf(stderr, "%s: %s\n", path, error.c_str());
            return 2;
        }
    }

    AnalyzerOptions analyzerOptions;
    std::string timeBase = "packet arrival time";
    if (network) {
        analyzerOptions.clock = ClockSource::Arrival;
    } else {
        const FileTimeBase tb = chooseFileTimeBase(std::filesystem::path(path), bitrate);
        analyzerOptions.clock = tb.clock;
        analyzerOptions.packetRate = tb.packetRate;
        timeBase = tb.description;
        if (!tb.timingAvailable)
            std::fprintf(stderr, "No PCR or TDT/TOT: stream time can't be measured, so timing checks and bitrates\n"
                                 "are off. Give the bitrate with --bitrate BPS.\n");
    }
    analyzerOptions.priority3 = p3;
    Analyzer analyzer(analyzerOptions);
    std::optional<ErrorCapture> capture;
    if (captureDir) {
        CaptureOptions co;
        co.directory = std::filesystem::path(captureDir);
        capture.emplace(co);
        capture->setClipCallback([&](const CaptureClip& clip) {
            if (quiet) return;
            const auto name = clip.path.filename().u8string();
            std::printf("%10.3f s  CLIP  %s%s\n", seconds(clip.end),
                        clip.error.empty() ? reinterpret_cast<const char*>(name.c_str()) : clip.error.c_str(),
                        clip.alarms.size() > 1 ? std::format(" ({} alarms)", clip.alarms.size()).c_str() : "");
            std::fflush(stdout);
        });
        capture->setVideoPidFilter([&](Pid pid) {
            for (const auto& [num, prog] : analyzer.programs())
                if (prog.pmt)
                    for (const auto& es : prog.pmt->streams)
                        if (es.pid == pid) return isVideoStreamType(es.streamType);
            return false;
        });
    }
    // Content checks: decoders fed from the packet callback, findings applied after each chunk.
    std::unique_ptr<vid::video::ContentMonitor> content;
    std::string contentNote = "--content not given";
    std::uint64_t contentPsi = ~0ull;
    if (contentChecks && !network && !runOptions.realtime) {
        contentNote = "files need --realtime: read at full speed they outrun the decoders";
        std::fprintf(stderr, "--content: %s\n", contentNote.c_str());
    } else if (contentChecks) {
        content = std::make_unique<vid::video::ContentMonitor>(contentOptions);
    }
    if (capture || content) {
        analyzer.setPacketCallback([&](std::span<const std::uint8_t> p, Pid pid, Time t) {
            if (capture) capture->onPacket(p, pid, t);
            if (!content) return;
            if (contentPsi != analyzer.psiVersion()) {
                content->setStreams(vid::video::contentStreams(analyzer.programs()));
                contentPsi = analyzer.psiVersion();
            }
            content->pushPacket(p, pid);
        });
    }
    std::vector<vid::video::ContentFinding> findings;
    auto applyContent = [&] {
        if (!content) return;
        findings.clear();
        content->takeFindings(findings);
        for (auto& f : findings) {
            if (f.raised)
                analyzer.raiseContent(f.indicator, f.pid, std::move(f.detail));
            else
                analyzer.clearContent(f.indicator, f.pid);
        }
    };

    analyzer.setCueCallback([&](const CueEvent& e) {
        if (quiet || (e.info && e.info->commandType == 0x00)) return; // splice_null: a heartbeat
        std::printf("%10.3f s  CUE   PID 0x%04X  %s", seconds(e.time), e.pid, e.summary.c_str());
        if (e.preRoll) std::printf(" (in %.3f s)", *e.preRoll);
        std::puts("");
        std::fflush(stdout);
    });
    analyzer.setAlarmCallback([&](const AlarmEvent& e) {
        if (!quiet) printAlarm(e);
        if (log.isOpen()) log.write(e);
        if (capture) capture->onAlarm(e);
    });

    auto checkDuration = [&](Time now) {
        if (duration && seconds(now) >= *duration) g_stop = true;
    };
    std::optional<UdpStats> netStats;
    std::optional<SrtStats> srtStats;
    if (srt) {
        SrtInput input;
        if (!input.open(*srtEndpoint, &error)) return 1; // already logged as an error
        if (!quiet) {
            if (srtEndpoint->mode == SrtMode::Listener)
                std::printf("SRT listener on port %u (%s)", input.boundPort(), toUrl(*srtEndpoint).c_str());
            else
                std::printf("SRT caller: %s", toUrl(*srtEndpoint).c_str());
            std::printf("%s. Alarms:\n", duration ? "" : " - press Ctrl+C to stop");
        }
        input.run(
            [&](std::span<const std::uint8_t> ts, Time arrival, const SrtStats& stats) {
                analyzer.feed(ts, arrival);
                applyContent();
                srtStats = stats;
                checkDuration(arrival);
            },
            [&](Time now, const SrtStats& stats) {
                analyzer.advance(now);
                applyContent();
                if (capture) capture->advance(now);
                srtStats = stats;
                checkDuration(now);
            },
            g_stop);
    } else if (udp) {
        UdpInput input;
        if (!input.open(*endpoint, &error)) return 1; // already logged as an error
        if (!quiet)
            std::printf("Listening on %s (local port %u)%s. Alarms:\n", toUrl(*endpoint).c_str(), input.boundPort(),
                        duration ? "" : " - press Ctrl+C to stop");
        input.run(
            [&](std::span<const std::uint8_t> ts, Time arrival, const UdpStats& stats) {
                analyzer.feed(ts, arrival);
                applyContent();
                netStats = stats;
                checkDuration(arrival);
            },
            [&](Time now, const UdpStats& stats) {
                analyzer.advance(now);
                applyContent();
                if (capture) capture->advance(now);
                netStats = stats;
                checkDuration(now);
            },
            g_stop);
    } else {
        FileInput input;
        if (!input.open(path, &error)) return 1; // already logged as an error
        if (!quiet) std::puts("Alarms:");
        runFile(
            input,
            [&](std::span<const std::uint8_t> chunk, Time arrival) {
                analyzer.feed(chunk, arrival);
                applyContent();
                return analyzer.now();
            },
            runOptions, &g_stop);
        if (!g_stop) {
            analyzer.endOfInput(); // read to the end
            if (content) {
                content->endOfStream(); // the last pictures, then their findings
                std::this_thread::sleep_for(std::chrono::milliseconds(300));
                applyContent();
            }
        }
    }
    std::optional<vid::video::ContentStatus> contentStatus;
    if (content) contentStatus = content->status();

    if (capture) {
        capture->finish();
        if (!quiet)
            std::printf("Captured %zu clip%s in %s", capture->clipCount(), capture->clipCount() == 1 ? "" : "s",
                        captureDir);
        if (!quiet && capture->heldOff())
            std::printf(" (%llu repeat%s of an alarm captured in the last %.0f s not captured)",
                        static_cast<unsigned long long>(capture->heldOff()), capture->heldOff() == 1 ? "" : "s",
                        seconds(capture->options().sameAlarmHoldOff));
        if (!quiet) std::puts("");
    }
    if (!quiet) std::puts("");
    if (netStats) printNetwork(*netStats);
    if (srtStats) printSrt(*srtStats);
    printReport(analyzer, maxEvents, timeBase, contentStatus ? &*contentStatus : nullptr, contentNote);
    vid::logging::shutdown();
    return 0;
}

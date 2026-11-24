// Panel drawing for App. Everything shown here comes from snap_ (a copy taken at 10 Hz)
// or from histories drained from the session; nothing touches the analyzer directly.
#include "ui/app.h"

#include "app/logging.h"
#include "core/describe.h"
#include "ui/ui_util.h"

#include <SDL3/SDL.h>
#include <imgui.h>
#include <implot.h>

#include <algorithm>

namespace vid::ui {

using core::Indicator;
using core::Pid;

namespace {

const ImVec4 kGreen{0.30f, 0.80f, 0.40f, 1.0f};
const ImVec4 kAmber{1.00f, 0.75f, 0.25f, 1.0f};
const ImVec4 kRed{1.00f, 0.38f, 0.38f, 1.0f};
const ImVec4 kGrey{0.55f, 0.55f, 0.55f, 1.0f};

void statusDot(const char* id, const ImVec4& color)
{
    const float h = ImGui::GetTextLineHeight();
    ImGui::ColorButton(id, color, ImGuiColorEditFlags_NoTooltip | ImGuiColorEditFlags_NoDragDrop, ImVec2(h, h));
}

// Two-column "label: value" row inside a table.
void row(const char* label, const std::string& value)
{
    ImGui::TableNextRow();
    ImGui::TableNextColumn();
    ImGui::TextDisabled("%s", label);
    ImGui::TableNextColumn();
    ImGui::TextUnformatted(value.c_str());
}

std::string pidText(std::optional<Pid> pid) { return pid ? std::format("0x{:04X}", *pid) : std::string("-"); }

bool hasData(const app::Snapshot& s) { return s.totalPackets > 0; }

// What each indicator checks, as implemented (tooltips in the TR 101 290 panel).
const char* indicatorRule(Indicator i)
{
    switch (i) {
    case Indicator::TsSyncLoss: return "Sync lost: 2 consecutive corrupted sync bytes (regained after 5 good ones).";
    case Indicator::SyncByteError: return "A sync byte other than 0x47 while in sync.";
    case Indicator::PatError:
        return "No PAT section on PID 0x0000 for more than 0.5 s, a table_id other than 0x00\n"
               "on PID 0x0000, or PID 0x0000 scrambled.";
    case Indicator::ContinuityCountError:
        return "continuity_counter out of order: a lost packet, or a packet repeated more than once.\n"
               "Packets without payload, PID 0x1FFF and the discontinuity_indicator are exempt.";
    case Indicator::PmtError: return "No PMT section on a PMT PID for more than 0.5 s, or the PMT PID scrambled.";
    case Indicator::PidError:
        return "A PID referenced in a PMT (stream or PCR) absent for more than 5 s.";
    case Indicator::TransportError: return "transport_error_indicator set in a packet header.";
    case Indicator::CrcError: return "CRC error in a CAT, PAT, PMT, NIT, EIT, BAT, SDT or TOT section.";
    case Indicator::PcrRepetitionError: return "More than 40 ms between consecutive PCRs on a PCR PID.";
    case Indicator::PcrDiscontinuityError:
        return "A PCR more than 100 ms after the previous one, or earlier than it,\n"
               "without the discontinuity_indicator.";
    case Indicator::PcrAccuracyError:
        return "A PCR more than 500 ns from the time its position in the stream implies.\n"
               "Only judged when the stream is constant-bitrate (fit over the last second).";
    case Indicator::PtsError:
        return "No PTS for more than 700 ms on a video or audio PID that's flowing\n"
               "(a PID that stopped is 1.6; a scrambled one can't be read).";
    case Indicator::CatError:
        return "Scrambled packets but no CAT (PID 0x0001), or a table_id other than 0x01 on PID 0x0001.";
    case Indicator::NitActualError:
        return "No NIT_actual (table_id 0x40) for more than 10 s, a table_id other than 0x40/0x41/0x72\n"
               "on the NIT PID, or the same section again within 25 ms.";
    case Indicator::NitOtherError:
        return "NIT_other (0x41), once seen, absent for more than 10 s; or a section again within 25 ms.";
    case Indicator::SiRepetitionError:
        return "An SI section repeated less often than its table's maximum: NIT/BAT/SDT other/\n"
               "EIT p/f other 10 s, SDT/EIT p/f actual 2 s, EIT schedule/TDT/TOT 30 s.\n"
               "(Gaps already reported by 3.1/3.5/3.6/3.8 as a missing table aren't repeated here.)";
    case Indicator::UnreferencedPid:
        return "A PID (above 0x001F) that the PAT, a PMT (streams, PCR, ECM) or the CAT (EMM)\n"
               "doesn't refer to, present for more than 0.5 s.";
    case Indicator::SdtActualError:
        return "No SDT_actual (0x42) for more than 2 s, a table_id other than 0x42/0x46/0x4A/0x72\n"
               "on PID 0x0011, or the same section again within 25 ms.";
    case Indicator::SdtOtherError: return "SDT_other (0x46), once seen, absent for more than 10 s.";
    case Indicator::EitActualError:
        return "No EIT present/following actual (0x4E) for more than 2 s, a table_id outside\n"
               "0x4E-0x6F/0x72 on PID 0x0012, or the same section again within 25 ms.";
    case Indicator::EitOtherError: return "EIT present/following other (0x4F), once seen, absent for more than 10 s.";
    case Indicator::EitPfError:
        return "EIT present/following actual without both sections: 0 (present) and 1 (following).";
    case Indicator::RstError: return "A table_id other than 0x71/0x72 on PID 0x0013, or a section again within 25 ms.";
    case Indicator::TdtError:
        return "No TDT (0x70) for more than 30 s, a table_id other than 0x70/0x72/0x73 on\n"
               "PID 0x0014, or a section again within 25 ms.";
    case Indicator::PesLengthError:
        return "A PES whose PES_packet_length (when not 0) doesn't match the bytes up to the next\n"
               "PES start on that PID. PES that lost packets (CC error, sync loss) aren't judged.\n"
               "Not part of TR 101 290.";
    case Indicator::PesStartError:
        return "A packet with payload_unit_start_indicator set whose payload doesn't begin with\n"
               "the PES start code 00 00 01, on a PID the PMT lists as carrying PES.\n"
               "Not part of TR 101 290.";
    case Indicator::PtsDtsError:
        return "PTS_DTS_flags '01' (forbidden), a DTS later than its PTS, or on a video or audio\n"
               "PID a decode time (DTS, else PTS) earlier than the previous PES's without the\n"
               "discontinuity_indicator. Not part of TR 101 290.";
    case Indicator::BlackPicture:
        return "98% of the picture at or below 10% of the luma range above black, for 2 s.\n"
               "Content check on the decoded video; not part of TR 101 290.";
    case Indicator::FrozenPicture:
        return "No region of the picture (16 x 9 grid) changing by more than 2 luma levels (mean)\n"
               "for 5 s. Black pictures are C.1 only. Content check; not part of TR 101 290.";
    case Indicator::AudioSilence:
        return "Every channel of an audio PID below -60 dBFS (RMS of 100 ms blocks) for 5 s.\n"
               "Content check; not part of TR 101 290.";
    case Indicator::LoudnessError:
        return "Gated loudness (ITU-R BS.1770-4) over the last 30 s more than 5 LU from the\n"
               "-23 LUFS target (EBU R128). Silence is C.3. Content check; not part of TR 101 290.";
    case Indicator::CaptionsMissing:
        return "A video PID that carried closed captions (CEA-608/708) with none for 10 s.\n"
               "Content check; not part of TR 101 290.";
    case Indicator::Count: break;
    }
    return "";
}

ImVec4 levelColor(spdlog::level::level_enum level)
{
    switch (level) {
    case spdlog::level::trace: return kGrey;
    case spdlog::level::debug: return {0.60f, 0.75f, 0.90f, 1.0f};
    case spdlog::level::warn: return kAmber;
    case spdlog::level::err:
    case spdlog::level::critical: return kRed;
    default: return ImGui::GetStyleColorVec4(ImGuiCol_Text);
    }
}

} // namespace

// Bits per second over the whole analysis so far (188-byte packets).
double App::averageBitrate(std::uint64_t packets) const
{
    const double s = seconds(snap_.elapsed);
    return s > 0 ? static_cast<double>(packets) * 188 * 8 / s : 0.0;
}

// ---------------------------------------------------------------------------
// Input
// ---------------------------------------------------------------------------

void App::drawInputPanel()
{
    ImGui::Begin("Input");
    const bool running = snap_.state == app::SessionState::Running;

    ImGui::BeginDisabled(running);
    int type = static_cast<int>(sourceType_);
    ImGui::RadioButton("File", &type, static_cast<int>(SourceType::File));
    ImGui::SameLine();
    ImGui::RadioButton("UDP / RTP", &type, static_cast<int>(SourceType::Udp));
    ImGui::SameLine();
    ImGui::RadioButton("SRT", &type, static_cast<int>(SourceType::Srt));
    sourceType_ = static_cast<SourceType>(type);
    ImGui::EndDisabled();
    ImGui::Spacing();

    if (sourceType_ == SourceType::File)
        drawFileInput(running);
    else if (sourceType_ == SourceType::Udp)
        drawUdpInput(running);
    else
        drawSrtInput(running);

    if (running) {
        const float half = (ImGui::GetContentRegionAvail().x - ImGui::GetStyle().ItemSpacing.x) / 2;
        if (ImGui::Button("Stop", ImVec2(half, 0))) session_.stop();
        ImGui::SameLine();
        if (ImGui::Button("Restart", ImVec2(-1, 0))) runAgain();
        ImGui::SetItemTooltip("Start this analysis over, with all counters, alarms and graphs cleared (F5).");
    } else {
        const bool again = fieldsMatchLastRun();
        const char* label = sourceType_ == SourceType::File ? (again ? "Analyze again" : "Analyze")
                                                            : (again ? "Receive again" : "Start receiving");
        if (ImGui::Button(label, ImVec2(-1, 0))) {
            if (again)
                runAgain(); // exactly as last time (a played clip stays uncaptured)
            else
                startAnalysis();
        }
        if (lastRun_) ImGui::SetItemTooltip("F5 runs the last analysis again, even after editing these fields.");
    }
    if (!inputError_.empty()) {
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextColored(kRed, "%s", inputError_.c_str());
        ImGui::PopTextWrapPos();
    }

    ImGui::Separator();
    const ImVec4 stateColor = snap_.state == app::SessionState::Running    ? kGreen
                              : snap_.state == app::SessionState::Failed   ? kRed
                              : snap_.state == app::SessionState::Finished ? ImGui::GetStyleColorVec4(ImGuiCol_Text)
                                                                           : kGrey;
    ImGui::TextColored(stateColor, "%s", app::stateName(snap_.state));
    if (snap_.sourceSize > 0) {
        const float fraction = static_cast<float>(static_cast<double>(snap_.bytesRead) / static_cast<double>(snap_.sourceSize));
        const std::string overlay = formatBytes(snap_.bytesRead) + " / " + formatBytes(snap_.sourceSize);
        ImGui::ProgressBar(fraction, ImVec2(-1, 0), overlay.c_str());
    }
    if (hasData(snap_)) {
        if (snap_.inSync)
            ImGui::TextColored(kGreen, "In sync, %zu-byte packets", snap_.packetSize);
        else
            ImGui::TextColored(kRed, "No sync");
        ImGui::Text("%s  %s", snap_.network || snap_.srt ? "Elapsed    " : "Stream time", formatTime(snap_.elapsed).c_str());
    }
    if (snap_.network) drawNetworkStats();
    if (snap_.srt) drawSrtStats();
    ImGui::Spacing();
    ImGui::TextDisabled("Tip: drop a file, or a udp:// or srt:// URL, on the window.");
    ImGui::End();
}

void App::drawFileInput(bool running)
{
    ImGui::BeginDisabled(running);
    ImGui::SetNextItemWidth(-ImGui::CalcTextSize("Browse...").x - ImGui::GetStyle().ItemSpacing.x * 2 -
                            ImGui::GetStyle().FramePadding.x * 2);
    const bool enter = ImGui::InputTextWithHint("##path", "path to a .ts file", pathBuf_, sizeof(pathBuf_),
                                                ImGuiInputTextFlags_EnterReturnsTrue);
    ImGui::SameLine();
    if (ImGui::Button("Browse...")) showOpenDialog();
    ImGui::Checkbox("Real-time pacing", &realtime_);
    ImGui::SetItemTooltip("Read at the stream's own rate (from its PCR) instead of as fast as possible.");
    ImGui::EndDisabled();
    if (enter && !running) startAnalysis();
}

void App::drawUdpInput(bool running)
{
    ImGui::BeginDisabled(running);
    const float labelWidth = ImGui::CalcTextSize("Encapsulation ").x;
    auto label = [&](const char* text) {
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(text);
        ImGui::SameLine(labelWidth);
        ImGui::SetNextItemWidth(-1);
    };

    label("Address");
    bool enter = ImGui::InputTextWithHint("##addr", "multicast group, or blank for any", udpAddress_, sizeof(udpAddress_),
                                          ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_CharsNoBlank);
    ImGui::SetItemTooltip("A multicast group (224.0.0.0-239.255.255.255) to join,\n"
                          "or a local address for unicast. Leave blank to receive unicast on any address.");
    label("Port");
    enter |= ImGui::InputInt("##port", &udpPort_, 0, 0, ImGuiInputTextFlags_EnterReturnsTrue);
    udpPort_ = std::clamp(udpPort_, 0, 65535);
    label("Source");
    enter |= ImGui::InputTextWithHint("##src", "optional: SSM sender address", udpSource_, sizeof(udpSource_),
                                      ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_CharsNoBlank);
    ImGui::SetItemTooltip("Source-specific multicast (IGMPv3): only accept the group from this sender.");

    label("Interface");
    drawInterfaceCombo("##iface", udpInterface_, "System default");
    ImGui::SetItemTooltip("The network card to join the multicast group on (or bind unicast to).");

    label("Encapsulation");
    static const char* kEncaps[] = {"Auto-detect", "UDP (TS in UDP)", "RTP"};
    ImGui::Combo("##encap", &udpEncap_, kEncaps, IM_ARRAYSIZE(kEncaps));
    ImGui::EndDisabled();

    ImGui::TextDisabled("%s", core::toUrl(udpEndpointFromFields()).c_str());
    if (enter && !running) startAnalysis();
}

bool App::drawInterfaceCombo(const char* id, int& index, const char* defaultLabel)
{
    const auto ifaceLabel = [&](int i) {
        if (i == 0 || static_cast<std::size_t>(i) > interfaces_.size()) return std::string(defaultLabel);
        const auto& nic = interfaces_[static_cast<std::size_t>(i) - 1];
        return nic.address + "  " + nic.name;
    };
    bool changed = false;
    if (ImGui::BeginCombo(id, ifaceLabel(index).c_str())) {
        refreshInterfaces(); // pick up adapters that came up since the last look
        for (int i = 0; i <= static_cast<int>(interfaces_.size()); ++i)
            if (ImGui::Selectable(ifaceLabel(i).c_str(), i == index)) {
                index = i;
                changed = true;
            }
        ImGui::EndCombo();
    }
    return changed;
}

void App::drawSrtInput(bool running)
{
    ImGui::BeginDisabled(running);
    const float labelWidth = ImGui::CalcTextSize("Passphrase ").x + ImGui::GetStyle().ItemSpacing.x;
    auto label = [&](const char* text) {
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(text);
        ImGui::SameLine(labelWidth);
        ImGui::SetNextItemWidth(-1);
    };
    const bool listener = srtMode_ == static_cast<int>(core::SrtMode::Listener);

    label("Mode");
    ImGui::RadioButton("Caller", &srtMode_, static_cast<int>(core::SrtMode::Caller));
    ImGui::SetItemTooltip("Connect to a remote SRT listener (an encoder or gateway).");
    ImGui::SameLine();
    ImGui::RadioButton("Listener", &srtMode_, static_cast<int>(core::SrtMode::Listener));
    ImGui::SetItemTooltip("Wait for a remote SRT caller to connect to this machine.");

    label(listener ? "Bind" : "Host");
    bool enter = ImGui::InputTextWithHint("##srthost", listener ? "local IP, or blank for any" : "host name or IPv4",
                                          srtHost_, sizeof(srtHost_),
                                          ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_CharsNoBlank);
    label("Port");
    enter |= ImGui::InputInt("##srtport", &srtPort_, 0, 0, ImGuiInputTextFlags_EnterReturnsTrue);
    srtPort_ = std::clamp(srtPort_, 0, 65535);

    if (!listener) {
        label("Adapter");
        drawInterfaceCombo("##srtadapter", srtAdapter_, "System default");
        ImGui::SetItemTooltip("The local network card to connect from.");
        label("Stream ID");
        enter |= ImGui::InputTextWithHint("##srtsid", "optional, e.g. #!::r=live/feed1,m=request", srtStreamId_,
                                          sizeof(srtStreamId_), ImGuiInputTextFlags_EnterReturnsTrue);
        ImGui::SetItemTooltip("Sent to the listener, which may use it to pick the stream (SRTO_STREAMID).");
    }

    label("Passphrase");
    const float showWidth = ImGui::CalcTextSize("Show").x + ImGui::GetFrameHeight() + ImGui::GetStyle().ItemSpacing.x * 2;
    ImGui::SetNextItemWidth(-showWidth);
    enter |= ImGui::InputTextWithHint("##srtpass", "blank = unencrypted, else 10-79 characters", srtPassphrase_,
                                      sizeof(srtPassphrase_),
                                      ImGuiInputTextFlags_EnterReturnsTrue |
                                          (srtShowPassphrase_ ? 0 : ImGuiInputTextFlags_Password));
    ImGui::SameLine();
    ImGui::Checkbox("Show", &srtShowPassphrase_);
    if (srtPassphrase_[0]) {
        label("Key length");
        static const char* kKeys[] = {"Default (AES-128, or the sender's)", "AES-128", "AES-192", "AES-256"};
        ImGui::Combo("##srtkey", &srtKeyLength_, kKeys, IM_ARRAYSIZE(kKeys));
    }

    label("Latency");
    ImGui::SetNextItemWidth(ImGui::CalcTextSize("00000").x + ImGui::GetStyle().FramePadding.x * 2);
    enter |= ImGui::InputInt("##srtlat", &srtLatency_, 0, 0, ImGuiInputTextFlags_EnterReturnsTrue);
    srtLatency_ = std::clamp(srtLatency_, 0, 60000);
    ImGui::SameLine();
    ImGui::TextDisabled("ms");
    ImGui::SetItemTooltip("Receiver latency: time allowed for retransmission. The larger of both sides' values is used.");
    ImGui::EndDisabled();

    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextDisabled("%s", core::toUrl(srtEndpointFromFields()).c_str());
    ImGui::PopTextWrapPos();
    if (enter && !running) startAnalysis();
}

void App::drawNetworkStats()
{
    const core::UdpStats& n = *snap_.network;
    ImGui::SeparatorText("Network");
    if (n.datagrams == 0) {
        ImGui::TextColored(kAmber, "Waiting for data on port %u...", n.localPort);
        return;
    }
    if (!ImGui::BeginTable("net", 2, ImGuiTableFlags_SizingFixedFit)) return;

    row("Sender", n.sender);
    row("Encapsulation", core::encapsulationName(n.detected));
    row("Datagrams", std::format("{}  ({} TS packets each)", n.datagrams, n.tsPacketsPerDatagram));
    const double silence = seconds(snap_.now - n.lastArrival);
    ImGui::TableNextRow();
    ImGui::TableNextColumn();
    ImGui::TextDisabled("Last data");
    ImGui::TableNextColumn();
    if (silence >= 1.0)
        ImGui::TextColored(kRed, "%.1f s ago", silence);
    else
        ImGui::TextUnformatted("receiving");
    ImGui::TableNextRow();
    ImGui::TableNextColumn();
    ImGui::TextDisabled("Max gap");
    ImGui::TableNextColumn();
    const double recentMs = seconds(n.maxGapRecent) * 1000;
    ImGui::TextColored(recentMs > 100 ? kAmber : ImGui::GetStyleColorVec4(ImGuiCol_Text), "%.1f ms", recentMs);
    ImGui::SameLine();
    ImGui::TextDisabled("(last 1 s; %.1f ms overall)", seconds(n.maxGap) * 1000);
    if (n.nonTsDatagrams) row("Non-TS datagrams", std::to_string(n.nonTsDatagrams));

    if (n.detected == core::Encapsulation::Rtp) {
        row("RTP", std::format("PT {}, SSRC 0x{:08X}", n.rtpPayloadType.value_or(0), n.rtpSsrc.value_or(0)));
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::TextDisabled("RTP lost");
        ImGui::TableNextColumn();
        if (n.rtpLost)
            ImGui::TextColored(kRed, "%llu", static_cast<unsigned long long>(n.rtpLost));
        else
            ImGui::TextUnformatted("0");
        row("Out of order", std::to_string(n.rtpOutOfOrder));
        row("Duplicates", std::to_string(n.rtpDuplicates));
        if (n.rtpResets || n.rtpSsrcChanges)
            row("Restarts", std::format("{} sequence jumps, {} SSRC changes", n.rtpResets, n.rtpSsrcChanges));
        if (n.rtpInvalid) row("Invalid RTP", std::to_string(n.rtpInvalid));
    }
    ImGui::EndTable();
}

void App::drawSrtStats()
{
    const core::SrtStats& s = *snap_.srt;
    ImGui::SeparatorText("SRT");
    if (!ImGui::BeginTable("srt", 2, ImGuiTableFlags_SizingFixedFit)) return;
    auto colored = [](const char* label, const ImVec4& color, const std::string& value) {
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::TextDisabled("%s", label);
        ImGui::TableNextColumn();
        ImGui::TextColored(color, "%s", value.c_str());
    };
    const ImVec4 text = ImGui::GetStyleColorVec4(ImGuiCol_Text);
    const bool connected = s.state == core::SrtConnectionState::Connected;

    std::string state = core::srtStateName(s.state);
    if (s.state == core::SrtConnectionState::Listening) state += std::format(" on port {}", s.localPort);
    if (connected) state += " for " + formatTime(snap_.now - s.connectedAt);
    colored("State", connected ? kGreen : kAmber, state);
    if (!s.peer.empty()) row(connected ? "Peer" : "Last peer", s.peer);
    if (!s.streamId.empty()) row("Stream ID", s.streamId);
    if (!s.lastError.empty()) colored(connected ? "Last error" : "Error", kAmber, s.lastError);
    row("Connections",
        std::format("{} ({} lost, {} failed attempts)", s.connections, s.disconnects, s.failedAttempts));
    if (connected) {
        const bool badKey = s.keyState == "no secret" || s.keyState == "bad secret" || s.keyState == "bad crypto mode";
        colored("Encryption", badKey ? kRed : text,
                s.encrypted ? std::format("AES-{}", s.keyLength * 8) : (s.keyState.empty() ? "-" : s.keyState));
        row("RTT", std::format("{:.1f} ms", s.rttMs));
        row("Latency", std::format("{} ms  (buffered {} ms)", s.latencyMs, s.receiveBufferMs));
        row("Link", std::format("{:.2f} Mbit/s received, {:.0f} Mbit/s estimated capacity", s.receiveRateMbps,
                                s.bandwidthMbps));
    }
    row("Packets", std::to_string(s.packetsReceived));
    colored("Lost", s.packetsLost ? kAmber : text,
            std::format("{} detected, {} retransmitted", s.packetsLost, s.packetsRetransmitted));
    colored("Dropped", s.packetsDropped ? kRed : text, std::format("{} (too late to recover)", s.packetsDropped));
    if (s.packetsUndecrypted) colored("Undecrypted", kRed, std::to_string(s.packetsUndecrypted));
    if (s.messages > 0) {
        row("Messages", std::format("{}  ({} TS packets each)", s.messages, s.tsPacketsPerMessage));
        const double silence = seconds(snap_.now - s.lastArrival);
        colored("Last data", silence >= 1.0 ? kRed : text,
                silence >= 1.0 ? std::format("{:.1f} s ago", silence) : std::string("receiving"));
        const double recentMs = seconds(s.maxGapRecent) * 1000;
        colored("Max gap", recentMs > 100 ? kAmber : text,
                std::format("{:.1f} ms (last 1 s; {:.1f} ms overall)", recentMs, seconds(s.maxGap) * 1000));
    }
    if (s.nonTsMessages) row("Non-TS messages", std::to_string(s.nonTsMessages));
    ImGui::EndTable();
}

// ---------------------------------------------------------------------------
// Overview: stream summary and program tree
// ---------------------------------------------------------------------------

void App::drawOverviewPanel()
{
    ImGui::Begin("Overview");
    if (!hasData(snap_)) {
        ImGui::TextDisabled("No analysis yet.");
        ImGui::End();
        return;
    }

    if (ImGui::BeginTable("summary", 2, ImGuiTableFlags_SizingFixedFit)) {
        row("Source", snap_.source);
        row("TS id", snap_.tsid ? std::to_string(*snap_.tsid) : "-");
        row("Bitrate", formatBitrate(snap_.bitrate));
        if (snap_.elapsed > core::Time{0})
            row("Average", formatBitrate(static_cast<double>(snap_.totalPackets) * 188 * 8 / seconds(snap_.elapsed)));
        row("Duration", formatTime(snap_.elapsed));
        row("Packets", std::to_string(snap_.totalPackets));
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::TextDisabled("Time base");
        ImGui::TableNextColumn();
        const bool noTiming = snap_.timeBase.starts_with("none");
        ImGui::PushTextWrapPos(0.0f);
        ImGui::TextColored(noTiming ? kAmber : ImGui::GetStyleColorVec4(ImGuiCol_Text), "%s", snap_.timeBase.c_str());
        ImGui::PopTextWrapPos();
        ImGui::SetItemTooltip("Where stream time comes from. Files use their PCR; without one, the packet rate\n"
                              "between the first and last TDT/TOT (UTC, 1 s resolution). Network inputs use\n"
                              "packet arrival time. Without any, timing checks and bitrates are off.");
        if (snap_.clockPid) row("Clock PID", pidText(snap_.clockPid));
        row("SI standard", std::format("{} ({})", core::siStandardName(snap_.siStandard), snap_.siEvidence));
        ImGui::SetItemTooltip("Judged from the tables the stream carries: DVB (NIT, EIT, TDT/TOT or RST; an SDT\n"
                              "alone doesn't count), ATSC (PSIP on PID 0x1FFB, or a GA94 registration), ISDB\n"
                              "(BIT on PID 0x0024), or none of them after 10 s.");
        if (snap_.dvbNetwork) {
            const auto& net = *snap_.dvbNetwork;
            row("Network", std::format("{} (id {}, NIT v{})", net.name.empty() ? "(no name)" : net.name, net.networkId,
                                       net.version));
            for (const auto& [id, ts] : net.transportStreams) {
                if (ts.delivery.empty() || (snap_.tsid && id != *snap_.tsid)) continue;
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::TextDisabled("Delivery");
                ImGui::TableNextColumn();
                ImGui::PushTextWrapPos(0.0f);
                ImGui::TextUnformatted(ts.delivery.c_str());
                ImGui::PopTextWrapPos();
                ImGui::SetItemTooltip("From the delivery system descriptor for this transport stream in the NIT.");
            }
        }
        if (snap_.networkPid) row("Network PID", pidText(snap_.networkPid));
        if (snap_.bytesSkipped) row("Bytes skipped", std::to_string(snap_.bytesSkipped));
        ImGui::EndTable();
    }

    const bool running = snap_.state == app::SessionState::Running;
    ImGui::SeparatorText(std::format("Programs ({})", snap_.programs.size()).c_str());
    for (const auto& [num, prog] : snap_.programs) {
        std::string label = std::format("Program {}", num);
        const auto svc = snap_.services.find(num);
        if (svc != snap_.services.end() && !svc->second.name.empty()) label += "  " + svc->second.name;
        label += std::format("###prog{}", num);
        const bool open = ImGui::TreeNodeEx(label.c_str(), ImGuiTreeNodeFlags_DefaultOpen);
        if (svc != snap_.services.end()) {
            const auto& s = svc->second;
            ImGui::SameLine();
            ImGui::TextDisabled("%s%s%s", s.provider.c_str(), s.provider.empty() || !s.serviceType ? "" : ", ",
                                s.serviceType ? core::serviceTypeName(*s.serviceType) : "");
        }
        if (!open) continue;
        // The IP streams the INT says this service carries.
        for (const auto& t : snap_.ipMacTables)
            for (const auto& e : t.entries) {
                if (!e.location || e.location->serviceId != num) continue;
                std::string targets;
                for (const auto& tg : e.targets) targets += (targets.empty() ? "" : ", ") + tg;
                ImGui::TextDisabled("IP %s", targets.c_str());
                if (e.timeSlice) ImGui::SetItemTooltip("%s", core::describeTimeSlice(*e.timeSlice).c_str());
            }
        if (!prog.pmt) {
            ImGui::TextColored(kAmber, "PMT 0x%04X not received", prog.pmtPid);
            ImGui::TreePop();
            continue;
        }
        ImGui::TextDisabled("PMT 0x%04X  v%u   PCR 0x%04X", prog.pmtPid, prog.pmt->version, prog.pmt->pcrPid);
        if (ImGui::BeginTable("streams", 4, ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_RowBg)) {
            for (const auto& es : prog.pmt->streams) {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::Text("0x%04X", es.pid);
                ImGui::TableNextColumn();
                ImGui::TextDisabled("0x%02X", es.streamType);
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(core::describeStream(es).c_str());
                ImGui::TableNextColumn();
                // While running: the last second. Afterwards: the whole analysis (bursty PIDs,
                // like DVB-H time slicing, are often silent in any one second).
                const auto it = snap_.pids.find(es.pid);
                if (it == snap_.pids.end())
                    ImGui::TextDisabled("absent");
                else if (running)
                    ImGui::TextUnformatted(formatBitrate(it->second.bitrate).c_str());
                else
                    ImGui::Text("%s avg", formatBitrate(averageBitrate(it->second.packets)).c_str());
            }
            ImGui::EndTable();
        }
        ImGui::TreePop();
    }

    // IP/MAC Notification Tables: which IP streams each service carries (DVB-H, IP datacast).
    for (const auto& t : snap_.ipMacTables) {
        std::string title = std::format("IP/MAC notification (INT), PID 0x{:04X}", t.pid);
        ImGui::SeparatorText(title.c_str());
        ImGui::TextDisabled("Platform 0x%06X %s%s%s, v%u", t.platformId, t.platformName.c_str(),
                            t.providerName.empty() || t.providerName == t.platformName ? "" : " / ",
                            t.providerName == t.platformName ? "" : t.providerName.c_str(), t.version);
        const ImGuiTableFlags flags = ImGuiTableFlags_SizingFixedFit | ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV;
        if (!ImGui::BeginTable(std::format("int{}", t.pid).c_str(), 3, flags)) continue;
        ImGui::TableSetupColumn("Target");
        ImGui::TableSetupColumn("Service");
        ImGui::TableSetupColumn("Time slicing / MPE-FEC");
        ImGui::TableHeadersRow();
        for (const auto& e : t.entries) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            for (const auto& tg : e.targets) ImGui::TextUnformatted(tg.c_str());
            ImGui::TableNextColumn();
            if (e.location) {
                const auto svc = snap_.services.find(e.location->serviceId);
                ImGui::Text("%u %s", e.location->serviceId,
                            svc != snap_.services.end() ? svc->second.name.c_str() : "");
                ImGui::SetItemTooltip("Network %u, original network %u, TS %u, component tag %u",
                                      e.location->networkId, e.location->originalNetworkId,
                                      e.location->transportStreamId, e.location->componentTag);
            }
            ImGui::TableNextColumn();
            if (e.timeSlice) {
                const auto& ts = *e.timeSlice;
                ImGui::Text("%s%s, max %d kbit/s", ts.timeSlicing ? "TS" : "-", ts.mpeFec == 1 ? " + FEC" : "",
                            ts.maxAverageRateKbps);
                ImGui::SetItemTooltip("%s", core::describeTimeSlice(ts).c_str());
            }
        }
        ImGui::EndTable();
    }
    ImGui::End();
}

// ---------------------------------------------------------------------------
// TR 101 290 status
// ---------------------------------------------------------------------------

void App::drawTr101290Panel()
{
    ImGui::Begin("TR 101 290");
    if (!hasData(snap_)) {
        ImGui::TextDisabled("No analysis yet.");
        ImGui::End();
        return;
    }

    // 2.4 only applies to constant-bitrate streams: say so instead of showing a green 0.
    const bool accuracyMeasured = std::any_of(snap_.pids.begin(), snap_.pids.end(),
                                              [](const auto& kv) { return kv.second.pcrAccuracyNs.has_value(); });
    const bool anyPcr =
        std::any_of(snap_.pids.begin(), snap_.pids.end(), [](const auto& kv) { return kv.second.pcrCount > 0; });
    const ImGuiTableFlags flags = ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_SizingFixedFit;
    for (int priority = 1; priority <= core::kContentChecks; ++priority) {
        static const char* kTitles[] = {"", "Priority 1", "Priority 2", "Priority 3 (DVB SI)", "PES checks (not TR 101 290)",
                                        "Content checks (decoded pictures and sound)"};
        static const char* kIds[] = {"", "p1", "p2", "p3", "pes", "content"};
        ImGui::SeparatorText(kTitles[priority]);
        if (priority == core::kContentChecks) {
            ImGui::Checkbox("Check content", &contentChecks_);
            ImGui::SetItemTooltip("Black and frozen pictures, silent audio, loudness off the -23 LUFS target,\n"
                                  "captions that stop. Decodes every video and audio stream, so it runs only\n"
                                  "on real-time inputs (network, or a file read in real time).\n"
                                  "Alarms come about a second after the picture or sound (decoding).\n"
                                  "Applies to the next analysis started.");
            if (contentChecks_ != (snap_.content.has_value() || snap_.contentNote != "off")) {
                ImGui::SameLine();
                ImGui::TextDisabled("(from the next analysis)");
            }
            if (!snap_.content) {
                ImGui::TextDisabled("Not checked in this analysis: %s.", snap_.contentNote.c_str());
                continue;
            }
        }
        if (priority == 3) {
            static const char* kModes[] = {"Auto (DVB streams only)", "On", "Off"};
            int mode = static_cast<int>(priority3_);
            ImGui::SetNextItemWidth(ImGui::GetFontSize() * 13);
            if (ImGui::Combo("Check DVB SI", &mode, kModes, IM_ARRAYSIZE(kModes)))
                priority3_ = static_cast<core::Priority3Mode>(mode);
            ImGui::SetItemTooltip("NIT, SDT, EIT and TDT presence and timing, and unreferenced PIDs.\n"
                                  "Non-DVB streams (ATSC, or plain ffmpeg output, which has an SDT but no\n"
                                  "NIT/EIT/TDT) would fail these checks throughout.\n"
                                  "Auto: checked once the stream is seen to carry DVB SI (a NIT, EIT, TDT/TOT\n"
                                  "or RST); not for ATSC, ISDB or streams without DVB SI.\n"
                                  "Applies to the next analysis started. Not covered: 3.3, 3.9 and 3.10\n"
                                  "(they need a T-STD buffer model).");
            if (priority3_ != snap_.priority3) {
                ImGui::SameLine();
                ImGui::TextDisabled("(from the next analysis)");
            }
            if (!snap_.priority3Active) {
                if (snap_.priority3 == core::Priority3Mode::Off)
                    ImGui::TextDisabled("Not checked in this analysis.");
                else if (snap_.siStandard == core::SiStandard::Unknown)
                    ImGui::TextDisabled("Waiting to see whether the stream carries DVB SI...");
                else if (snap_.siStandard == core::SiStandard::None)
                    ImGui::TextDisabled("Not checked: the stream carries no DVB SI (%s).", snap_.siEvidence.c_str());
                else
                    ImGui::TextDisabled("Not checked: the stream is %s (%s), not DVB.",
                                        core::siStandardName(snap_.siStandard), snap_.siEvidence.c_str());
                continue;
            }
        }
        if (!ImGui::BeginTable(kIds[priority], 5, flags)) continue;
        ImGui::TableSetupColumn("##status");
        ImGui::TableSetupColumn("Id");
        ImGui::TableSetupColumn("Indicator", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("Errors");
        ImGui::TableSetupColumn("Last error");
        ImGui::TableHeadersRow();

        for (std::size_t i = 0; i < core::kIndicatorCount; ++i) {
            const auto ind = static_cast<Indicator>(i);
            if (core::info(ind).priority != priority) continue;
            const auto& stats = snap_.indicators[i];
            const bool active = std::any_of(snap_.activeAlarms.begin(), snap_.activeAlarms.end(),
                                            [&](const core::ActiveAlarm& a) { return a.indicator == ind; });
            const bool notApplicable = ind == Indicator::PcrAccuracyError && stats.count == 0 && !accuracyMeasured;
            const ImVec4 color = active ? kRed : stats.count ? kAmber : notApplicable ? kGrey : kGreen;

            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::PushID(static_cast<int>(i));
            statusDot("##dot", color);
            ImGui::PopID();
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(core::info(ind).id);
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(core::info(ind).name);
            ImGui::SetItemTooltip("%s", indicatorRule(ind));
            ImGui::TableNextColumn();
            if (stats.count)
                ImGui::TextColored(color, "%llu", static_cast<unsigned long long>(stats.count));
            else if (notApplicable) {
                if (anyPcr) {
                    ImGui::TextDisabled("n/a (VBR)");
                    ImGui::SetItemTooltip("No PCR PID looked constant-bitrate, so PCR accuracy can't be judged:\n"
                                          "in a variable-bitrate stream a PCR's position says nothing about its time.");
                } else {
                    ImGui::TextDisabled("n/a (no PCR)");
                    ImGui::SetItemTooltip("The stream carries no PCR, so there is nothing to judge.");
                }
            } else
                ImGui::TextDisabled("0");
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(stats.lastTime ? formatTime(*stats.lastTime).c_str() : "");
        }
        ImGui::EndTable();
    }
    ImGui::TextDisabled("Red: alarm active   Amber: errors earlier   Green: no errors   Grey: not applicable");
    ImGui::End();
}

// ---------------------------------------------------------------------------
// PID table
// ---------------------------------------------------------------------------

void App::drawPidPanel()
{
    ImGui::Begin("PIDs");
    if (!hasData(snap_)) {
        ImGui::TextDisabled("No analysis yet.");
        ImGui::End();
        return;
    }

    enum Col { CPid, CDesc, CPackets, CRate, CAvg, CShare, CCc, CTei, CScr, CPcr, CCrc, CCount };
    struct Row {
        Pid pid;
        std::string desc;
        const core::PidStats* s;
    };
    std::vector<Row> rows;
    rows.reserve(snap_.pids.size());
    for (const auto& [pid, s] : snap_.pids) rows.push_back({pid, core::describePid(pid, snap_.programs, snap_.networkPid, &snap_.services), &s});

    const ImGuiTableFlags flags = ImGuiTableFlags_Sortable | ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV |
                                  ImGuiTableFlags_Resizable | ImGuiTableFlags_ScrollX | ImGuiTableFlags_ScrollY |
                                  ImGuiTableFlags_Hideable | ImGuiTableFlags_SizingFixedFit;
    if (ImGui::BeginTable("pids", CCount, flags)) {
        ImGui::TableSetupScrollFreeze(1, 1); // keep the header row and PID column visible
        ImGui::TableSetupColumn("PID", ImGuiTableColumnFlags_DefaultSort, 0, CPid);
        ImGui::TableSetupColumn("Content", ImGuiTableColumnFlags_WidthFixed,
                                ImGui::CalcTextSize("MPEG-2 Video (prog 65535)").x, CDesc);
        ImGui::TableSetupColumn("Packets", 0, 0, CPackets);
        ImGui::TableSetupColumn("Bitrate", 0, 0, CRate);
        ImGui::TableSetupColumn("Average", 0, 0, CAvg);
        ImGui::TableSetupColumn("%", 0, 0, CShare);
        ImGui::TableSetupColumn("CC err", 0, 0, CCc);
        ImGui::TableSetupColumn("TEI", 0, 0, CTei);
        ImGui::TableSetupColumn("Scrambled", 0, 0, CScr);
        ImGui::TableSetupColumn("PCRs", 0, 0, CPcr);
        ImGui::TableSetupColumn("CRC err", 0, 0, CCrc);
        ImGui::TableHeadersRow();

        if (ImGuiTableSortSpecs* specs = ImGui::TableGetSortSpecs(); specs && specs->SpecsCount > 0) {
            const ImGuiTableColumnSortSpecs& spec = specs->Specs[0];
            auto key = [&](const Row& r) -> double {
                switch (spec.ColumnUserID) {
                case CPackets: return static_cast<double>(r.s->packets);
                case CRate: return r.s->bitrate;
                case CAvg: return static_cast<double>(r.s->packets);
                case CShare: return static_cast<double>(r.s->packets);
                case CCc: return static_cast<double>(r.s->ccErrors);
                case CTei: return static_cast<double>(r.s->transportErrors);
                case CScr: return static_cast<double>(r.s->scrambledPackets);
                case CPcr: return static_cast<double>(r.s->pcrCount);
                case CCrc: return static_cast<double>(r.s->crcErrors);
                default: return r.pid;
                }
            };
            const bool asc = spec.SortDirection == ImGuiSortDirection_Ascending;
            std::stable_sort(rows.begin(), rows.end(), [&](const Row& a, const Row& b) {
                if (spec.ColumnUserID == CDesc) return asc ? a.desc < b.desc : a.desc > b.desc;
                return asc ? key(a) < key(b) : key(a) > key(b);
            });
        }

        auto count = [](std::uint64_t n, bool bad) {
            if (n == 0)
                ImGui::TextDisabled("0");
            else if (bad)
                ImGui::TextColored(kRed, "%llu", static_cast<unsigned long long>(n));
            else
                ImGui::Text("%llu", static_cast<unsigned long long>(n));
        };
        for (const Row& r : rows) {
            const auto& s = *r.s;
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::Text("0x%04X", r.pid);
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(r.desc.c_str());
            ImGui::TableNextColumn();
            ImGui::Text("%llu", static_cast<unsigned long long>(s.packets));
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(formatBitrate(s.bitrate).c_str());
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(formatBitrate(averageBitrate(s.packets)).c_str());
            ImGui::TableNextColumn();
            ImGui::Text("%.2f", 100.0 * static_cast<double>(s.packets) / static_cast<double>(snap_.totalPackets));
            ImGui::TableNextColumn();
            count(s.ccErrors, true);
            ImGui::TableNextColumn();
            count(s.transportErrors, true);
            ImGui::TableNextColumn();
            count(s.scrambledPackets, false);
            ImGui::TableNextColumn();
            count(s.pcrCount, false);
            ImGui::TableNextColumn();
            count(s.crcErrors, true);
        }
        ImGui::EndTable();
    }
    ImGui::End();
}

// ---------------------------------------------------------------------------
// Alarms: active list and raise/clear history
// ---------------------------------------------------------------------------

void App::drawAlarmsPanel()
{
    ImGui::Begin("Alarms");

    ImGui::SeparatorText(std::format("Active ({})", snap_.activeAlarms.size()).c_str());
    if (snap_.activeAlarms.empty()) {
        ImGui::TextDisabled("None");
    } else if (ImGui::BeginTable("active", 4, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingFixedFit)) {
        for (const auto& a : snap_.activeAlarms) {
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TextColored(kRed, "%s %s", core::info(a.indicator).id, core::info(a.indicator).name);
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(pidText(a.pid).c_str());
            ImGui::TableNextColumn();
            ImGui::Text("since %s, %llu error%s", formatTime(a.raisedAt).c_str(),
                        static_cast<unsigned long long>(a.errors), a.errors == 1 ? "" : "s");
            ImGui::TableNextColumn();
            ImGui::TextDisabled("%s", a.detail.c_str());
        }
        ImGui::EndTable();
    }

    ImGui::Spacing();
    if (!ImGui::BeginTabBar("alarmTabs")) {
        ImGui::End();
        return;
    }
    const ImGuiTableFlags flags = ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY | ImGuiTableFlags_BordersInnerV |
                                  ImGuiTableFlags_Resizable | ImGuiTableFlags_SizingFixedFit;
    auto width = [](const char* sample) { return ImGui::CalcTextSize(sample).x; };

    // Every error occurrence, not just alarm changes: one row per run of an indicator
    // + PID (until its alarm clears), with how many errors and when.
    const std::string errorsTab = std::format("All errors ({})###errors", errorTotal_);
    if (ImGui::BeginTabItem(errorsTab.c_str())) {
        // Filter by indicator (only those with errors are offered).
        const char* current = errorFilter_ < 0 ? "All indicators" : core::kIndicatorInfo[static_cast<std::size_t>(errorFilter_)].name;
        ImGui::SetNextItemWidth(width("PCR_discontinuity_indicator_error (000000)") + ImGui::GetFrameHeight());
        if (ImGui::BeginCombo("##errfilter", current)) {
            if (ImGui::Selectable("All indicators", errorFilter_ < 0)) errorFilter_ = -1;
            for (std::size_t i = 0; i < core::kIndicatorCount; ++i) {
                if (snap_.indicators[i].count == 0) continue;
                const std::string label = std::format("{} {} ({})", core::kIndicatorInfo[i].id, core::kIndicatorInfo[i].name,
                                                      snap_.indicators[i].count);
                if (ImGui::Selectable(label.c_str(), errorFilter_ == static_cast<int>(i))) errorFilter_ = static_cast<int>(i);
            }
            ImGui::EndCombo();
        }
        ImGui::SameLine();
        ImGui::Checkbox("Auto-scroll##err", &errorsAutoScroll_);
        ImGui::SameLine();
        if (ImGui::Button("Clear##err")) clearErrorRows();
        ImGui::SameLine();
        ImGui::TextDisabled("(?)");
        ImGui::SetItemTooltip("One row per run of errors on an indicator and PID: it grows (red, Last and Count\n"
                              "updating) until that alarm clears; the next error starts a new row.\n"
                              "Detail is the latest error's.%s",
                              errorRowBase_ > 0 ? "\nOlder rows were dropped; the counts in TR 101 290 are complete." : "");

        std::vector<std::size_t> rows;
        rows.reserve(errorRows_.size());
        for (std::size_t i = 0; i < errorRows_.size(); ++i)
            if (errorFilter_ < 0 || static_cast<int>(errorRows_[i].indicator) == errorFilter_) rows.push_back(i);

        if (ImGui::BeginTable("errors", 6, flags)) {
            ImGui::TableSetupScrollFreeze(0, 1);
            ImGui::TableSetupColumn("First", ImGuiTableColumnFlags_WidthFixed, width("00:00:00.000"));
            ImGui::TableSetupColumn("Last", ImGuiTableColumnFlags_WidthFixed, width("00:00:00.000"));
            ImGui::TableSetupColumn("Count", ImGuiTableColumnFlags_WidthFixed, width("0000000"));
            ImGui::TableSetupColumn("Indicator", ImGuiTableColumnFlags_WidthFixed, width("2.3b PCR_discontinuity_indicator_error"));
            ImGui::TableSetupColumn("PID", ImGuiTableColumnFlags_WidthFixed, width("0x0000"));
            ImGui::TableSetupColumn("Detail (latest)", ImGuiTableColumnFlags_WidthStretch);
            ImGui::TableHeadersRow();
            ImGuiListClipper clipper;
            clipper.Begin(static_cast<int>(rows.size()));
            while (clipper.Step()) {
                for (int r = clipper.DisplayStart; r < clipper.DisplayEnd; ++r) {
                    const auto& e = errorRows_[rows[static_cast<std::size_t>(r)]];
                    const bool active = !e.closedAt;
                    if (active) ImGui::PushStyleColor(ImGuiCol_Text, kRed);
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(formatTime(e.first).c_str());
                    ImGui::TableNextColumn();
                    if (e.count > 1) ImGui::TextUnformatted(formatTime(e.last).c_str());
                    ImGui::TableNextColumn();
                    ImGui::Text("%llu", static_cast<unsigned long long>(e.count));
                    ImGui::TableNextColumn();
                    ImGui::Text("%s %s", core::info(e.indicator).id, core::info(e.indicator).name);
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(pidText(e.pid).c_str());
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(e.detail.c_str());
                    if (active) ImGui::PopStyleColor();
                }
            }
            if (errorsAutoScroll_ && ImGui::GetScrollY() >= ImGui::GetScrollMaxY()) ImGui::SetScrollHereY(1.0f);
            ImGui::EndTable();
        }
        ImGui::EndTabItem();
    }

    const std::string historyTab = std::format("Alarm history ({})###history", alarmHistory_.size());
    if (ImGui::BeginTabItem(historyTab.c_str())) {
        ImGui::Checkbox("Auto-scroll", &alarmsAutoScroll_);
        ImGui::SameLine();
        if (ImGui::Button("Clear")) alarmHistory_.clear();

        if (ImGui::BeginTable("history", 5, flags)) {
            // Fixed widths from sample text: auto-fit would only see the rows visible on the first frame.
            ImGui::TableSetupScrollFreeze(0, 1);
            ImGui::TableSetupColumn("Stream time", ImGuiTableColumnFlags_WidthFixed, width("00:00:00.000"));
            ImGui::TableSetupColumn("Event", ImGuiTableColumnFlags_WidthFixed, width("RAISE"));
            ImGui::TableSetupColumn("Indicator", ImGuiTableColumnFlags_WidthFixed, width("1.4 Continuity_count_error"));
            ImGui::TableSetupColumn("PID", ImGuiTableColumnFlags_WidthFixed, width("0x0000"));
            ImGui::TableSetupColumn("Detail", ImGuiTableColumnFlags_WidthStretch);
            ImGui::TableHeadersRow();

            ImGuiListClipper clipper;
            clipper.Begin(static_cast<int>(alarmHistory_.size()));
            while (clipper.Step()) {
                for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
                    const auto& e = alarmHistory_[static_cast<std::size_t>(i)];
                    const bool raised = e.transition == core::AlarmTransition::Raised;
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(formatTime(e.time).c_str());
                    ImGui::TableNextColumn();
                    ImGui::TextColored(raised ? kRed : kGreen, raised ? "RAISE" : "CLEAR");
                    ImGui::TableNextColumn();
                    ImGui::Text("%s %s", core::info(e.indicator).id, core::info(e.indicator).name);
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(pidText(e.pid).c_str());
                    ImGui::TableNextColumn();
                    if (raised)
                        ImGui::TextUnformatted(e.detail.c_str());
                    else
                        ImGui::TextDisabled("%llu error%s over %.3f s", static_cast<unsigned long long>(e.errors),
                                            e.errors == 1 ? "" : "s", seconds(e.time - e.raisedAt));
                }
            }
            if (alarmsAutoScroll_ && ImGui::GetScrollY() >= ImGui::GetScrollMaxY()) ImGui::SetScrollHereY(1.0f);
            ImGui::EndTable();
        }
        ImGui::EndTabItem();
    }

    // SCTE 35 cue messages (ad breaks, program boundaries).
    const std::string cuesTab = std::format("SCTE-35 ({})###cues", cues_.size());
    if (ImGui::BeginTabItem(cuesTab.c_str())) {
        if (cues_.empty())
            ImGui::TextDisabled(snap_.cueCount ? "Only splice_null heartbeats so far (%llu)."
                                               : "No SCTE 35 messages (PIDs with stream_type 0x86).",
                                static_cast<unsigned long long>(snap_.cueCount));
        else if (ImGui::BeginTable("cues", 5, flags)) {
            ImGui::TableSetupScrollFreeze(0, 1);
            ImGui::TableSetupColumn("Stream time", ImGuiTableColumnFlags_WidthFixed, width("00:00:00.000"));
            ImGui::TableSetupColumn("PID", ImGuiTableColumnFlags_WidthFixed, width("0x0000"));
            ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthFixed, width("signal"));
            ImGui::TableSetupColumn("Pre-roll", ImGuiTableColumnFlags_WidthFixed, width("Pre-roll"));
            ImGui::TableSetupColumn("Message", ImGuiTableColumnFlags_WidthStretch);
            ImGui::TableHeadersRow();
            ImGuiListClipper clipper;
            clipper.Begin(static_cast<int>(cues_.size()));
            while (clipper.Step()) {
                for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
                    const auto& c = cues_[static_cast<std::size_t>(i)];
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(formatTime(c.time).c_str());
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(pidText(c.pid).c_str());
                    ImGui::TableNextColumn();
                    if (!c.info)
                        ImGui::TextColored(kRed, "bad");
                    else if (c.info->commandType == 0x05 && c.info->eventId && !c.info->cancel)
                        ImGui::TextColored(c.info->outOfNetwork ? kAmber : kGreen, c.info->outOfNetwork ? "OUT" : "IN");
                    else
                        ImGui::TextDisabled("%s", c.info->commandType == 0x06 ? "signal" : c.info->cancel ? "cancel" : "");
                    ImGui::TableNextColumn();
                    if (c.preRoll) ImGui::Text("%.1f s", *c.preRoll);
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(c.summary.c_str());
                }
            }
            if (alarmsAutoScroll_ && ImGui::GetScrollY() >= ImGui::GetScrollMaxY()) ImGui::SetScrollHereY(1.0f);
            ImGui::EndTable();
        }
        ImGui::EndTabItem();
    }
    ImGui::EndTabBar();
    ImGui::End();
}

// ---------------------------------------------------------------------------
// Bitrate graph
// ---------------------------------------------------------------------------

void App::drawBitratePanel()
{
    ImGui::Begin("Bitrate");
    if (sampleTimes_.empty()) {
        ImGui::TextDisabled("No data yet (one sample per second of stream time).");
        ImGui::End();
        return;
    }
    ImGui::Checkbox("Per-PID lines", &plotPerPid_);
    ImGui::SameLine();
    ImGui::TextDisabled("Click a legend entry to hide it.");

    // Pad the fit vertically: a constant bitrate would otherwise lie on the frame.
    ImPlot::PushStyleVar(ImPlotStyleVar_FitPadding, ImVec2(0.0f, 0.1f));
    // (applied when the plot fits, at EndPlot: popped after it)
    if (ImPlot::BeginPlot("##bitrate", ImVec2(-1, -1))) {
        ImPlot::SetupAxes("Stream time (s)", "Mbit/s", ImPlotAxisFlags_AutoFit, ImPlotAxisFlags_AutoFit);
        const int n = static_cast<int>(sampleTimes_.size());
        ImPlot::PlotLine("Total", sampleTimes_.data(), sampleTotal_.data(), n);
        if (plotPerPid_) {
            for (const auto& [pid, series] : samplePids_) {
                std::string desc = core::describePid(pid, snap_.programs, snap_.networkPid, &snap_.services);
                const std::string label = std::format("0x{:04X} {}", pid, desc);
                ImPlot::PlotLine(label.c_str(), sampleTimes_.data(), series.data(), n);
            }
        }
        ImPlot::EndPlot();
    }
    ImPlot::PopStyleVar();
    ImGui::End();
}

// ---------------------------------------------------------------------------
// Application log (diagnostics)
// ---------------------------------------------------------------------------

void App::drawLogPanel()
{
    if (!ImGui::Begin("Log")) {
        ImGui::End();
        return;
    }

    static const char* kLevels[] = {"trace", "debug", "info", "warn", "error", "critical"};
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 7);
    ImGui::Combo("Level", &logMinLevel_, kLevels, IM_ARRAYSIZE(kLevels));
    ImGui::SameLine();
    ImGui::Checkbox("Auto-scroll", &logAutoScroll_);
    ImGui::SameLine();
    if (ImGui::Button("Open folder")) {
        const std::string url = "file:///" + vid::logging::defaultLogDir().generic_string();
        if (!SDL_OpenURL(url.c_str())) uiLog()->warn("Could not open {}: {}", url, SDL_GetError());
    }
    if (auto file = vid::logging::currentLogFile()) {
        ImGui::SameLine();
        ImGui::TextDisabled("%s", file->string().c_str());
    }
    ImGui::Separator();

    const auto all = vid::logging::recentLines();
    std::vector<const vid::logging::LogLine*> lines;
    lines.reserve(all.size());
    for (const auto& l : all)
        if (static_cast<int>(l.level) >= logMinLevel_) lines.push_back(&l);

    ImGui::BeginChild("lines", ImVec2(0, 0), ImGuiChildFlags_None, ImGuiWindowFlags_HorizontalScrollbar);
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>(lines.size()));
    while (clipper.Step()) {
        for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
            const auto& l = *lines[static_cast<std::size_t>(i)];
            const auto lvl = spdlog::level::to_string_view(l.level);
            ImGui::TextColored(levelColor(l.level), "%s %-5.*s [%s] %s", l.time.c_str(), static_cast<int>(lvl.size()),
                               lvl.data(), l.logger.c_str(), l.text.c_str());
        }
    }
    if (logAutoScroll_ && ImGui::GetScrollY() >= ImGui::GetScrollMaxY()) ImGui::SetScrollHereY(1.0f);
    ImGui::EndChild();
    ImGui::End();
}

// ---------------------------------------------------------------------------
// Video: the decoded picture of one video PID
// ---------------------------------------------------------------------------

void App::drawVideoPanel()
{
    ImGui::Begin("Video");

    // Which PID to show.
    struct Option {
        Pid pid;
        std::uint8_t type;
        std::uint16_t program;
    };
    std::vector<Option> options;
    for (const auto& [num, prog] : snap_.programs)
        if (prog.pmt)
            for (const auto& es : prog.pmt->streams)
                if (video::codecForStreamType(es.streamType) != video::Codec::None)
                    options.push_back({es.pid, es.streamType, num});
    auto optionLabel = [this](const Option& o) {
        return std::format("0x{:04X}  {}  ({})", o.pid, video::codecName(video::codecForStreamType(o.type)),
                           core::programLabel(o.program, &snap_.services));
    };
    std::string current = "Auto";
    if (videoPid_)
        current = std::format("0x{:04X}", *videoPid_);
    else if (videoActive_)
        current = std::format("Auto: 0x{:04X}", videoActive_->pid);
    ImGui::SetNextItemWidth(ImGui::CalcTextSize("Auto: 0x0000 (more)").x + ImGui::GetFrameHeight() * 2);
    if (ImGui::BeginCombo("##vpid", current.c_str())) {
        if (ImGui::Selectable("Auto (first video stream)", !videoPid_)) videoPid_.reset();
        for (const auto& o : options)
            if (ImGui::Selectable(optionLabel(o).c_str(), videoPid_ == o.pid)) videoPid_ = o.pid;
        ImGui::EndCombo();
    }
    ImGui::SetItemTooltip("The video PID to decode. Auto picks the first video stream in the PMTs.");

    const video::DecoderStats st = video_.stats();
    if (st.width > 0) {
        ImGui::SameLine();
        ImGui::Text("%dx%d%s  %s", st.width, st.height, st.interlaced ? "i" : "", video::codecName(st.codec));
        ImGui::SameLine();
        ImGui::TextDisabled("%s  %s  %.1f fps", st.profile.c_str(), st.pixelFormat.c_str(), st.framesPerSecond);
        ImGui::SetItemTooltip("Pictures decoded per second (faster than the stream when a file is read at full speed).");
        ImGui::TextDisabled("%llu pictures, %llu key", static_cast<unsigned long long>(st.frames),
                            static_cast<unsigned long long>(st.keyFrames));
        ImGui::SameLine();
        const bool bad = st.corruptFrames || st.decodeErrors;
        ImGui::TextColored(bad ? kRed : kGrey, "%llu damaged, %llu decode errors",
                           static_cast<unsigned long long>(st.corruptFrames),
                           static_cast<unsigned long long>(st.decodeErrors));
        ImGui::SetItemTooltip("Damaged: pictures the decoder had to conceal errors in.\n"
                              "Decode errors: compressed frames it rejected.");
        if (st.overflows) {
            ImGui::SameLine();
            ImGui::TextColored(kAmber, "%llu skips", static_cast<unsigned long long>(st.overflows));
            ImGui::SetItemTooltip("The decoder fell behind and skipped ahead (the input is faster than real time).");
        }
    }
    // Audio: which PID, mute and volume.
    {
        struct AudioOption {
            Pid pid;
            core::AudioCoding coding;
            std::uint16_t program;
        };
        std::vector<AudioOption> audioOptions;
        for (const auto& [num, prog] : snap_.programs)
            if (prog.pmt)
                for (const auto& es : prog.pmt->streams)
                    if (const auto coding = core::audioCoding(es); coding != core::AudioCoding::None)
                        audioOptions.push_back({es.pid, coding, num});
        std::string currentAudio = audioOff_ ? "Off" : audioPid_ ? std::format("0x{:04X}", *audioPid_) : "Auto";
        if (!audioOff_ && !audioPid_ && audioActive_) currentAudio = std::format("Auto: 0x{:04X}", audioActive_->pid);
        ImGui::SetNextItemWidth(ImGui::CalcTextSize("Auto: 0x0000 (more)").x + ImGui::GetFrameHeight() * 2);
        if (ImGui::BeginCombo("##apid", currentAudio.c_str())) {
            if (ImGui::Selectable("Auto (first audio stream of the video's program)", !audioOff_ && !audioPid_)) {
                audioOff_ = false;
                audioPid_.reset();
            }
            if (ImGui::Selectable("Off", audioOff_)) audioOff_ = true;
            for (const auto& o : audioOptions) {
                std::string label = std::format("0x{:04X}  {}  ({})", o.pid, core::audioCodingName(o.coding),
                                                core::programLabel(o.program, &snap_.services));
                if (!video::AudioDecoder::canDecode(o.coding)) label += "  (not supported)";
                if (ImGui::Selectable(label.c_str(), !audioOff_ && audioPid_ == o.pid)) {
                    audioOff_ = false;
                    audioPid_ = o.pid;
                }
            }
            ImGui::EndCombo();
        }
        ImGui::SetItemTooltip("The audio PID to play. Auto picks the first audio stream of the video's program.\n"
                              "Audio plays only when the input comes in real time (Real-time pacing, or a\n"
                              "network input); the pictures are then shown in step with it, by their PTS.");
        ImGui::SameLine();
        ImGui::Checkbox("Mute", &audioMuted_);
        ImGui::SameLine();
        int volume = static_cast<int>(audioVolume_ * 100.0f + 0.5f);
        ImGui::SetNextItemWidth(ImGui::GetFontSize() * 6);
        if (ImGui::SliderInt("##volume", &volume, 0, 100, "%d%%")) audioVolume_ = static_cast<float>(volume) / 100.0f;
        ImGui::SameLine();
        const video::AudioStats as = audio_.stats();
        if (snap_.state == app::SessionState::Idle || audioOff_) {
            // nothing to say
        } else if (!audioAllowed_) {
            ImGui::TextDisabled("Audio plays with Real-time pacing or a network input.");
        } else if (!audioError_.empty()) {
            ImGui::TextColored(kAmber, "No audio device: %s", audioError_.c_str());
        } else if (audioActive_ && !video::AudioDecoder::canDecode(audioActive_->coding)) {
            ImGui::TextDisabled("%s audio isn't supported (MPEG audio, AAC, AC-3 and E-AC-3 are).",
                                core::audioCodingName(audioActive_->coding));
        } else if (audioActive_ && as.sampleRate > 0) {
            ImGui::Text("%s  %.1f kHz  %s%s%s", core::audioCodingName(as.coding), as.sampleRate / 1000.0,
                        as.layout.c_str(), as.profile.empty() ? "" : "  ", as.profile.c_str());
            if (as.decodeErrors) {
                ImGui::SameLine();
                ImGui::TextColored(kRed, "%llu decode errors", static_cast<unsigned long long>(as.decodeErrors));
                ImGui::SetItemTooltip("%s", as.lastError.c_str());
            }
            ImGui::SameLine();
            if (audioClock())
                ImGui::TextDisabled("in sync");
            else
                ImGui::TextDisabled("buffering...");
            ImGui::SetItemTooltip("In sync: pictures are shown when the audio being heard reaches their PTS.\n"
                                  "Buffering: filling %.0f ms of audio first; pictures are shown as decoded.",
                                  kAudioPrebuffer * 1000.0);
        } else if (audioActive_) {
            ImGui::TextDisabled("%s", !as.lastError.empty() ? as.lastError.c_str() : "Waiting for audio...");
        } else if (!snap_.programs.empty()) {
            ImGui::TextDisabled("No audio stream in this program.");
        }
    }

    const bool fastFile = snap_.state == app::SessionState::Running && !snap_.network && !snap_.srt && !realtime_;
    if (fastFile && videoActive_)
        ImGui::TextColored(kAmber, "Reading faster than real time: turn on Real-time pacing to watch the video.");

    const ImVec2 avail = ImGui::GetContentRegionAvail();
    if (havePicture_ && videoTexture_ && avail.x > 1 && avail.y > 1) {
        const double aspect = picture_.displayAspect > 0 ? picture_.displayAspect
                                                         : static_cast<double>(picture_.width) / picture_.height;
        float w = avail.x;
        float h = static_cast<float>(w / aspect);
        if (h > avail.y) {
            h = avail.y;
            w = static_cast<float>(h * aspect);
        }
        const ImVec2 pos = ImGui::GetCursorPos();
        ImGui::SetCursorPos(ImVec2(pos.x + (avail.x - w) / 2, pos.y + (avail.y - h) / 2));
        ImGui::Image(ImTextureRef(static_cast<ImTextureID>(reinterpret_cast<std::intptr_t>(videoTexture_))),
                     ImVec2(w, h));
        if (picture_.corrupt) // the decoder concealed errors in this picture
            ImGui::GetWindowDrawList()->AddRect(ImGui::GetItemRectMin(), ImGui::GetItemRectMax(),
                                                ImGui::GetColorU32(kRed), 0.0f, 0, 3.0f);
    } else {
        std::string status;
        if (snap_.state == app::SessionState::Idle)
            status = "Open a file or start receiving to see the video.";
        else if (!st.lastError.empty() && st.frames == 0)
            status = "Video: " + st.lastError;
        else if (videoActive_)
            status = st.pesPackets ? "Waiting for a picture (a key frame)..." : "Waiting for video data...";
        else if (!snap_.programs.empty())
            status = "No video stream we can decode (MPEG-2, H.264 or HEVC) in the PMTs.";
        else
            status = "Waiting for the PMT...";
        const ImVec2 size = ImGui::CalcTextSize(status.c_str());
        const ImVec2 pos = ImGui::GetCursorPos();
        ImGui::SetCursorPos(ImVec2(pos.x + std::max(0.0f, (avail.x - size.x) / 2), pos.y + std::max(0.0f, (avail.y - size.y) / 2)));
        ImGui::TextDisabled("%s", status.c_str());
    }
    ImGui::End();
}

// ---------------------------------------------------------------------------
// Captures: clips saved around alarms
// ---------------------------------------------------------------------------

void App::drawCapturesPanel()
{
    ImGui::Begin("Captures");
    const bool running = snap_.state == app::SessionState::Running;

    ImGui::Checkbox("Capture each alarm", &captureEnabled_);
    ImGui::SetItemTooltip("When an alarm is raised, save the TS from 2 s before to 2 s after it as a .ts clip.\n"
                          "The clip starts at the last video key frame before that (up to 8 s earlier) so the\n"
                          "video can be decoded. Other alarms during the clip go in the same clip.\n"
                          "The same alarm on the same PID is captured at most once a minute.\n"
                          "Running a file again doesn't capture it again into the same folder.\n"
                          "Applies to the next analysis started.");
    ImGui::SameLine();
    if (!running)
        ImGui::TextDisabled("2 s before + 2 s after");
    else if (!snap_.captureEnabled)
        ImGui::TextDisabled("not capturing: %s", captureOffReason_.empty() ? "off" : captureOffReason_.c_str());
    else if (snap_.captureRecording)
        ImGui::TextColored(kRed, "Recording a clip...");
    else
        ImGui::TextColored(kGreen, "Armed (%zu captured)", snap_.captureClips);
    if (snap_.captureEnabled && snap_.captureHeldOff) {
        ImGui::SameLine();
        ImGui::TextDisabled("%llu repeats skipped", static_cast<unsigned long long>(snap_.captureHeldOff));
        ImGui::SetItemTooltip("Raises of an alarm already captured less than 60 s (stream time) ago.\n"
                              "They're still counted and listed as alarms; they just don't get their own clip.");
    }

    ImGui::BeginDisabled(running);
    ImGui::SetNextItemWidth(-ImGui::CalcTextSize("Open").x - ImGui::GetStyle().ItemSpacing.x - ImGui::GetStyle().FramePadding.x * 2);
    ImGui::InputText("##capdir", captureDir_, sizeof(captureDir_));
    ImGui::SetItemTooltip("Folder for the clips (created when needed).");
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (ImGui::Button("Open")) openFolder(pathFromUtf8(captureDir_));

    if (clips_.empty()) {
        ImGui::TextDisabled("No clips yet.");
        ImGui::End();
        return;
    }
    const ImGuiTableFlags flags = ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV | ImGuiTableFlags_ScrollY |
                                  ImGuiTableFlags_SizingFixedFit;
    if (ImGui::BeginTable("clips", 5, flags)) {
        ImGui::TableSetupScrollFreeze(0, 1);
        ImGui::TableSetupColumn("At");
        ImGui::TableSetupColumn("Alarm", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("Length");
        ImGui::TableSetupColumn("Size");
        ImGui::TableSetupColumn("##actions");
        ImGui::TableHeadersRow();
        std::optional<std::filesystem::path> play;
        for (std::size_t n = clips_.size(); n-- > 0;) { // newest first
            const core::CaptureClip& clip = clips_[n];
            const core::AlarmEvent& first = clip.alarms.front();
            ImGui::PushID(static_cast<int>(n));
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(formatTime(clip.triggerTime).c_str());
            ImGui::TableNextColumn();
            std::string alarm = std::format("{} {}", core::info(first.indicator).id, core::info(first.indicator).name);
            if (first.pid) alarm += std::format("  PID 0x{:04X}", *first.pid);
            if (clip.alarms.size() > 1) alarm += std::format("  +{} more", clip.alarms.size() - 1);
            if (!clip.error.empty())
                ImGui::TextColored(kRed, "%s: %s", alarm.c_str(), clip.error.c_str());
            else
                ImGui::TextUnformatted(alarm.c_str());
            if (ImGui::BeginItemTooltip()) {
                const auto name = clip.path.filename().u8string();
                ImGui::TextUnformatted(reinterpret_cast<const char*>(name.c_str()));
                for (const auto& e : clip.alarms) {
                    ImGui::Text("%s  %s %s", formatTime(e.time).c_str(), core::info(e.indicator).id,
                                core::info(e.indicator).name);
                    if (e.pid) {
                        ImGui::SameLine();
                        ImGui::Text("PID 0x%04X", *e.pid);
                    }
                    ImGui::SameLine();
                    ImGui::TextDisabled("%s", e.detail.c_str());
                }
                ImGui::EndTooltip();
            }
            ImGui::TableNextColumn();
            ImGui::Text("%.1f s%s", seconds(clip.end - clip.start), clip.complete ? "" : " (cut short)");
            ImGui::SetItemTooltip("%.1f s before the alarm%s, %.1f s after%s.", seconds(clip.triggerTime - clip.start),
                                  clip.startsAtKeyFrame ? " (from the last key frame, so the video decodes)" : "",
                                  seconds(clip.end - clip.triggerTime),
                                  clip.complete ? "" : " (the input ended)");
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(formatBytes(clip.bytes).c_str());
            ImGui::TableNextColumn();
            ImGui::BeginDisabled(!clip.error.empty());
            if (ImGui::SmallButton("Play")) play = clip.path;
            ImGui::SetItemTooltip("Analyze this clip in real time, with its video.\nStops the current analysis.");
            ImGui::EndDisabled();
            ImGui::PopID();
        }
        ImGui::EndTable();
        if (play) playClip(*play);
    }
    ImGui::End();
}

} // namespace vid::ui

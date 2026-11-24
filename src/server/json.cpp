#include "server/json.h"

#include "core/describe.h"
#include "core/psi.h"
#include "core/si.h"
#include "video/video_decoder.h"

namespace vid::server {

double seconds(core::Time t) { return std::chrono::duration<double>(t).count(); }

std::string utf8(const std::filesystem::path& p)
{
    const std::u8string s = p.u8string();
    return {reinterpret_cast<const char*>(s.data()), s.size()};
}

std::filesystem::path pathFromUtf8(const std::string& s)
{
    return std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(s.data()), s.size()));
}

namespace {

Json optPid(std::optional<core::Pid> pid) { return pid ? Json(*pid) : Json(nullptr); }

const char* indicatorId(core::Indicator i) { return core::info(i).id; }

Json toJson(const core::ActiveAlarm& a)
{
    return {{"indicator", indicatorId(a.indicator)}, {"pid", optPid(a.pid)},
            {"raisedAt", seconds(a.raisedAt)},        {"lastError", seconds(a.lastError)},
            {"errors", a.errors},                     {"detail", a.detail}};
}

Json toJson(const core::PidStats& s, const std::string& description)
{
    Json j = {{"pid", s.pid},
              {"description", description},
              {"packets", s.packets},
              {"ccErrors", s.ccErrors},
              {"transportErrors", s.transportErrors},
              {"scrambledPackets", s.scrambledPackets},
              {"crcErrors", s.crcErrors},
              {"firstSeen", seconds(s.firstSeen)},
              {"lastSeen", seconds(s.lastSeen)},
              {"bitrate", s.bitrate}};
    if (s.pcrCount) {
        j["pcr"] = {{"count", s.pcrCount},
                    {"maxInterval", seconds(s.pcrIntervalMax)},
                    {"accuracyNs", s.pcrAccuracyNs ? Json(*s.pcrAccuracyNs) : Json(nullptr)},
                    {"constantRate", s.pcrConstantRate}};
    }
    return j;
}

Json toJson(const core::ElementaryStream& es)
{
    const core::AudioCoding coding = core::audioCoding(es);
    Json j = {{"pid", es.pid},
              {"streamType", es.streamType},
              {"streamTypeName", core::streamTypeName(es.streamType)},
              {"description", core::describeStream(es)}};
    if (coding != core::AudioCoding::None) j["audio"] = core::audioCodingName(coding);
    if (const auto codec = video::codecForStreamType(es.streamType); codec != video::Codec::None)
        j["video"] = video::codecName(codec); // decodable for the video view
    return j;
}

Json toJson(const core::ProgramInfo& p, const std::map<std::uint16_t, core::SdtService>& services)
{
    Json j = {{"number", p.programNumber}, {"pmtPid", p.pmtPid}};
    if (auto it = services.find(p.programNumber); it != services.end()) {
        const core::SdtService& s = it->second;
        j["service"] = {{"name", s.name},
                        {"provider", s.provider},
                        {"type", s.serviceType ? Json(*s.serviceType) : Json(nullptr)},
                        {"typeName", s.serviceType ? core::serviceTypeName(*s.serviceType) : ""}};
    }
    if (p.pmt) {
        Json streams = Json::array();
        for (const auto& es : p.pmt->streams) streams.push_back(toJson(es));
        j["pmt"] = {{"version", p.pmt->version}, {"pcrPid", p.pmt->pcrPid}, {"streams", std::move(streams)}};
    }
    return j;
}

Json toJson(const core::UdpStats& n)
{
    Json j = {{"localPort", n.localPort},
              {"sender", n.sender},
              {"encapsulation", core::encapsulationName(n.detected)},
              {"datagrams", n.datagrams},
              {"bytes", n.bytes},
              {"tsPacketsPerDatagram", n.tsPacketsPerDatagram},
              {"nonTsDatagrams", n.nonTsDatagrams},
              {"lastArrival", seconds(n.lastArrival)},
              {"maxGap", seconds(n.maxGap)},
              {"maxGapRecent", seconds(n.maxGapRecent)}};
    if (n.detected == core::Encapsulation::Rtp) {
        j["rtp"] = {{"packets", n.rtpPackets},   {"invalid", n.rtpInvalid},       {"lost", n.rtpLost},
                    {"duplicates", n.rtpDuplicates}, {"outOfOrder", n.rtpOutOfOrder}, {"resets", n.rtpResets},
                    {"payloadType", n.rtpPayloadType ? Json(*n.rtpPayloadType) : Json(nullptr)},
                    {"ssrc", n.rtpSsrc ? Json(*n.rtpSsrc) : Json(nullptr)},
                    {"ssrcChanges", n.rtpSsrcChanges}};
    }
    return j;
}

Json toJson(const core::SrtStats& s)
{
    return {{"mode", core::srtModeName(s.mode)},
            {"state", core::srtStateName(s.state)},
            {"localPort", s.localPort},
            {"peer", s.peer},
            {"streamId", s.streamId},
            {"connections", s.connections},
            {"disconnects", s.disconnects},
            {"failedAttempts", s.failedAttempts},
            {"lastError", s.lastError},
            {"connectedAt", seconds(s.connectedAt)},
            {"encrypted", s.encrypted},
            {"keyLength", s.keyLength},
            {"keyState", s.keyState},
            {"packetsReceived", s.packetsReceived},
            {"packetsLost", s.packetsLost},
            {"packetsRetransmitted", s.packetsRetransmitted},
            {"packetsDropped", s.packetsDropped},
            {"packetsUndecrypted", s.packetsUndecrypted},
            {"bytesReceived", s.bytesReceived},
            {"rttMs", s.rttMs},
            {"bandwidthMbps", s.bandwidthMbps},
            {"receiveRateMbps", s.receiveRateMbps},
            {"latencyMs", s.latencyMs},
            {"receiveBufferMs", s.receiveBufferMs},
            {"lastArrival", seconds(s.lastArrival)},
            {"maxGap", seconds(s.maxGap)},
            {"maxGapRecent", seconds(s.maxGapRecent)}};
}

Json toJson(const core::NetworkInfo& n)
{
    Json ts = Json::array();
    for (const auto& [id, t] : n.transportStreams)
        ts.push_back({{"tsid", t.transportStreamId}, {"onid", t.originalNetworkId}, {"delivery", t.delivery}});
    return {{"networkId", n.networkId}, {"version", n.version}, {"name", n.name}, {"transportStreams", std::move(ts)}};
}

Json toJson(const core::IpMacTable& t)
{
    Json entries = Json::array();
    for (const auto& e : t.entries) {
        Json j = {{"targets", e.targets}};
        if (e.location)
            j["location"] = {{"onid", e.location->originalNetworkId},
                             {"tsid", e.location->transportStreamId},
                             {"serviceId", e.location->serviceId},
                             {"componentTag", e.location->componentTag}};
        if (e.timeSlice) j["timeSlice"] = core::describeTimeSlice(*e.timeSlice);
        entries.push_back(std::move(j));
    }
    return {{"pid", t.pid},
            {"platformId", t.platformId},
            {"platformName", t.platformName},
            {"providerName", t.providerName},
            {"version", t.version},
            {"entries", std::move(entries)}};
}

} // namespace

Json toJson(const app::Snapshot& s)
{
    Json indicators = Json::array();
    for (std::size_t i = 0; i < core::kIndicatorCount; ++i) {
        const auto& st = s.indicators[i];
        indicators.push_back({{"count", st.count}, {"last", st.lastTime ? Json(seconds(*st.lastTime)) : Json(nullptr)}});
    }
    Json active = Json::array();
    for (const auto& a : s.activeAlarms) active.push_back(toJson(a));
    Json pids = Json::array();
    for (const auto& [pid, st] : s.pids)
        pids.push_back(toJson(st, core::describePid(pid, s.programs, s.networkPid, &s.services)));
    Json programs = Json::array();
    for (const auto& [num, p] : s.programs) programs.push_back(toJson(p, s.services));
    Json ints = Json::array();
    for (const auto& t : s.ipMacTables) ints.push_back(toJson(t));

    Json j = {{"state", app::stateName(s.state)},
              {"source", s.source},
              {"bytesRead", s.bytesRead},
              {"sourceSize", s.sourceSize},
              {"now", seconds(s.now)},
              {"elapsed", seconds(s.elapsed)},
              {"inSync", s.inSync},
              {"packetSize", s.packetSize},
              {"totalPackets", s.totalPackets},
              {"bytesSkipped", s.bytesSkipped},
              {"bitrate", s.bitrate},
              {"clockPid", optPid(s.clockPid)},
              {"tsid", s.tsid ? Json(*s.tsid) : Json(nullptr)},
              {"networkPid", optPid(s.networkPid)},
              {"timeBase", s.timeBase},
              {"siStandard", core::siStandardName(s.siStandard)},
              {"siEvidence", s.siEvidence},
              {"priority3", core::priority3ModeName(s.priority3)},
              {"priority3Active", s.priority3Active},
              {"indicators", std::move(indicators)},
              {"activeAlarms", std::move(active)},
              {"pids", std::move(pids)},
              {"programs", std::move(programs)},
              {"ipMacTables", std::move(ints)},
              {"cueCount", s.cueCount},
              {"capture",
               {{"enabled", s.captureEnabled},
                {"recording", s.captureRecording},
                {"clips", s.captureClips},
                {"heldOff", s.captureHeldOff}}}};
    j["network"] = s.network ? toJson(*s.network) : Json(nullptr);
    j["srt"] = s.srt ? toJson(*s.srt) : Json(nullptr);
    j["dvbNetwork"] = s.dvbNetwork ? toJson(*s.dvbNetwork) : Json(nullptr);
    if (s.content) {
        const auto& o = s.content->options;
        Json video = Json::array();
        for (const auto& v : s.content->video)
            video.push_back({{"pid", v.pid},
                             {"pictures", v.pictures},
                             {"luma", v.luma},
                             {"black", v.black},
                             {"blackFor", v.blackFor},
                             {"stillFor", v.stillFor},
                             {"captions", {{"cea608", (v.captions & video::kCaptions608) != 0},
                                           {"cea708", (v.captions & video::kCaptions708) != 0}}},
                             {"captionsAgo", v.captionsAgo ? Json(*v.captionsAgo) : Json(nullptr)}});
        j["content"] = {{"active", true},
                        {"note", ""},
                        {"options",
                         {{"blackSeconds", o.blackSeconds},
                          {"freezeSeconds", o.freezeSeconds},
                          {"silenceSeconds", o.silenceSeconds},
                          {"loudnessTarget", o.loudnessTarget},
                          {"loudnessTolerance", o.loudnessTolerance},
                          {"loudnessWindow", o.loudnessWindow},
                          {"captionLossSeconds", o.captionLossSeconds}}},
                        {"video", std::move(video)}};
    } else {
        j["content"] = {{"active", false}, {"note", s.contentNote}};
    }
    return j;
}

Json toJson(const core::CueEvent& c)
{
    Json j = {{"time", seconds(c.time)},
              {"pid", c.pid},
              {"summary", c.summary},
              {"preRoll", c.preRoll ? Json(*c.preRoll) : Json(nullptr)}};
    if (!c.info) {
        j["command"] = "malformed";
        return j;
    }
    const auto& s = *c.info;
    j["command"] = core::spliceCommandName(s.commandType);
    j["encrypted"] = s.encrypted;
    if (s.eventId) {
        j["eventId"] = *s.eventId;
        j["cancel"] = s.cancel;
        j["out"] = s.outOfNetwork;
        j["immediate"] = s.immediate;
    }
    if (s.spliceTime) j["spliceTime"] = static_cast<double>(*s.spliceTime) / 90'000.0;
    if (s.breakDuration) j["duration"] = static_cast<double>(*s.breakDuration) / 90'000.0;
    Json segs = Json::array();
    for (const auto& g : s.segmentations) {
        Json x = {{"eventId", g.eventId}, {"cancel", g.cancel}, {"typeId", g.typeId}, {"type", core::segmentationTypeName(g.typeId)}};
        if (g.duration) x["duration"] = static_cast<double>(*g.duration) / 90'000.0;
        if (!g.upid.empty()) x["upid"] = g.upid;
        segs.push_back(std::move(x));
    }
    if (!segs.empty()) j["segmentations"] = std::move(segs);
    return j;
}

Json toJson(const core::AlarmEvent& a)
{
    return {{"transition", a.transition == core::AlarmTransition::Raised ? "raised" : "cleared"},
            {"indicator", indicatorId(a.indicator)},
            {"pid", optPid(a.pid)},
            {"time", seconds(a.time)},
            {"raisedAt", seconds(a.raisedAt)},
            {"lastError", seconds(a.lastError)},
            {"errors", a.errors},
            {"detail", a.detail}};
}

Json toJson(const core::ErrorEvent& e)
{
    return {{"time", seconds(e.time)}, {"indicator", indicatorId(e.indicator)}, {"pid", optPid(e.pid)}, {"detail", e.detail}};
}

Json toJson(const app::BitrateSample& b)
{
    Json pids = Json::object();
    for (const auto& [pid, rate] : b.pids) pids[std::to_string(pid)] = rate;
    return {{"time", seconds(b.time)}, {"total", b.total}, {"pids", std::move(pids)}};
}

Json toJson(const core::CaptureClip& c)
{
    Json alarms = Json::array();
    for (const auto& a : c.alarms) alarms.push_back(toJson(a));
    return {{"path", utf8(c.path)},       {"error", c.error},       {"trigger", seconds(c.triggerTime)},
            {"start", seconds(c.start)},  {"end", seconds(c.end)},  {"startsAtKeyFrame", c.startsAtKeyFrame},
            {"packets", c.packets},       {"bytes", c.bytes},       {"complete", c.complete},
            {"alarms", std::move(alarms)}};
}

Json indicatorTable()
{
    Json t = Json::array();
    for (const auto& i : core::kIndicatorInfo) t.push_back({{"id", i.id}, {"name", i.name}, {"priority", i.priority}});
    return t;
}

} // namespace vid::server

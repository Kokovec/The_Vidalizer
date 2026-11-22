#include "core/describe.h"

#include <format>
#include <span>

namespace vid::core {

namespace {

// data_broadcast_id (ETSI TS 101 162), from a data_broadcast_id_descriptor in the PMT.
const char* dataBroadcastName(std::uint16_t id)
{
    switch (id) {
    case 0x0001: return "Data pipe";
    case 0x0002: return "Asynchronous data stream";
    case 0x0003: return "Synchronous data stream";
    case 0x0004: return "Synchronised data stream";
    case 0x0005: return "MPE";
    case 0x0006: return "DSM-CC data carousel";
    case 0x0007: return "DSM-CC object carousel";
    case 0x0008: return "DVB ATM";
    case 0x0009: return "Higher protocols (async)";
    case 0x000A: return "System software update";
    case 0x000B: return "IP/MAC notification (INT)";
    case 0x00F0: return "MHP object carousel";
    case 0x00F1: return "MHP multiprotocol encapsulation";
    default: return nullptr;
    }
}

// What a stream's descriptors say it carries, for stream types that don't
// (PES private data, private sections): EN 300 468 and registration descriptors.
std::optional<std::string> contentFromDescriptors(std::span<const std::uint8_t> d)
{
    std::optional<std::string> found;
    for (std::size_t i = 0; i + 2 <= d.size();) {
        const std::uint8_t tag = d[i];
        const std::size_t len = d[i + 1];
        if (i + 2 + len > d.size()) break;
        const auto body = d.subspan(i + 2, len);
        i += 2 + len;
        switch (tag) {
        case 0x6F: { // application_signalling_descriptor: AIT
            if (body.size() >= 2 && (((body[0] << 8) | body[1]) & 0x7FFF) == 0x0010) return "AIT (HbbTV)";
            return "AIT";
        }
        case 0x56: return "Teletext";
        case 0x59: return "DVB subtitles";
        case 0x6A: return "AC-3 audio";
        case 0x7A: return "E-AC-3 audio";
        case 0x7B: return "DTS audio";
        case 0x7C: return "AAC audio";
        case 0x7F: // extension descriptor
            if (!body.empty() && body[0] == 0x15) return "AC-4 audio";
            break;
        case 0x8A: return "SCTE-35 cue"; // cue_identifier_descriptor (SCTE 35)
        case 0x05: // registration_descriptor: keep looking, a DVB descriptor is more specific
            if (body.size() >= 4 && !found) {
                const std::string id(reinterpret_cast<const char*>(body.data()), 4);
                if (id == "AC-3") found = "AC-3 audio";
                else if (id == "EAC3") found = "E-AC-3 audio";
                else if (id == "Opus") found = "Opus audio";
                else if (id == "BSSD") found = "SMPTE 302M audio";
                else if (id == "KLVA") found = "KLV metadata";
                else if (id == "ID3 ") found = "ID3 metadata";
                else if (id == "CUEI") found = "SCTE-35 cue";
            }
            break;
        default: break;
        }
    }
    return found;
}

} // namespace

std::string describeStream(const ElementaryStream& es)
{
    std::string name = streamTypeName(es.streamType);
    if (es.streamType >= 0x80) name += std::format(" 0x{:02X}", es.streamType);
    if (const auto id = findDataBroadcastId(es.descriptors)) {
        const char* what = dataBroadcastName(*id);
        return what ? std::format("{} ({})", what, name) : std::format("data broadcast 0x{:04X} ({})", *id, name);
    }
    if (es.streamType == 0x05 || es.streamType == 0x06 || es.streamType == 0x15 || es.streamType >= 0x80)
        if (const auto what = contentFromDescriptors(es.descriptors)) return std::format("{} ({})", *what, name);
    return name;
}

std::string programLabel(std::uint16_t program, const std::map<std::uint16_t, SdtService>* services)
{
    std::string label = "prog " + std::to_string(program);
    if (services)
        if (auto it = services->find(program); it != services->end() && !it->second.name.empty())
            label += " \"" + it->second.name + "\"";
    return label;
}

std::string describePid(Pid pid, const std::map<std::uint16_t, ProgramInfo>& programs, std::optional<Pid> networkPid,
                        const std::map<std::uint16_t, SdtService>* services)
{
    if (pid == kPatPid) return "PAT";
    if (pid == kNullPid) return "null";
    if (networkPid == pid) return "NIT";
    for (const auto& [num, prog] : programs) {
        if (prog.pmtPid == pid) {
            std::string s = "PMT " + std::to_string(num);
            if (services)
                if (auto it = services->find(num); it != services->end() && !it->second.name.empty())
                    s += " \"" + it->second.name + "\"";
            return s;
        }
        if (!prog.pmt) continue;
        for (const auto& es : prog.pmt->streams)
            if (es.pid == pid) return describeStream(es) + " (" + programLabel(num, services) + ")";
        if (prog.pmt->pcrPid == pid) return "PCR (" + programLabel(num, services) + ")";
    }
    switch (pid) { // reserved DVB SI PIDs (EN 300 468)
    case 0x0001: return "CAT";
    case 0x0002: return "TSDT";
    case 0x0010: return "NIT (DVB)";
    case 0x0011: return "SDT/BAT (DVB)";
    case 0x0012: return "EIT (DVB)";
    case 0x0013: return "RST (DVB)";
    case 0x0014: return "TDT/TOT (DVB)";
    case 0x0015: return "Network synchronization (DVB)";
    case 0x0016: return "RNT (DVB)";
    case 0x001C: return "Inband signalling (DVB)";
    case 0x001D: return "Measurement (DVB)";
    case 0x001E: return "DIT (DVB)";
    case 0x001F: return "SIT (DVB)";
    // ISDB (ARIB STD-B10, ABNT NBR 15603): only named when nothing references them
    case 0x0023: return "SDTT (ISDB)";
    case 0x0024: return "BIT (ISDB)";
    case 0x0025: return "NBIT/LDT (ISDB)";
    case 0x0026: return "M-EIT (ISDB)";
    case 0x0027: return "L-EIT (ISDB, 1-seg)";
    case 0x0028: return "SDTT (ISDB)";
    case 0x0029: return "CDT (ISDB)";
    case 0x1FF0: return "IIP (ISDB-T)";
    case 0x1FFB: return "ATSC PSIP";
    default: return "";
    }
}

} // namespace vid::core

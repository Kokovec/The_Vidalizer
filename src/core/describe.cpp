#include "core/describe.h"

namespace vid::core {

std::string describePid(Pid pid, const std::map<std::uint16_t, ProgramInfo>& programs, std::optional<Pid> networkPid)
{
    if (pid == kPatPid) return "PAT";
    if (pid == kNullPid) return "null";
    if (networkPid == pid) return "NIT";
    for (const auto& [num, prog] : programs) {
        if (prog.pmtPid == pid) return "PMT " + std::to_string(num);
        if (!prog.pmt) continue;
        for (const auto& es : prog.pmt->streams)
            if (es.pid == pid) return std::string(streamTypeName(es.streamType)) + " (prog " + std::to_string(num) + ")";
        if (prog.pmt->pcrPid == pid) return "PCR (prog " + std::to_string(num) + ")";
    }
    switch (pid) { // well-known DVB SI PIDs (not parsed yet)
    case 0x0001: return "CAT";
    case 0x0010: return "NIT (DVB)";
    case 0x0011: return "SDT/BAT (DVB)";
    case 0x0012: return "EIT (DVB)";
    case 0x0014: return "TDT/TOT (DVB)";
    default: return "";
    }
}

} // namespace vid::core

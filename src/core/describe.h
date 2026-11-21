#pragma once

#include "core/analyzer.h"

#include <map>
#include <optional>
#include <string>

namespace vid::core {

// Short human-readable description of what a PID carries, e.g. "PAT",
// "PMT 1", "H.264/AVC (prog 1)", "SDT/BAT (DVB)". With `services` (from the SDT),
// programs carry their service name: "H.264/AVC (prog 1 ""News"")". Empty if unknown.
std::string describePid(Pid pid, const std::map<std::uint16_t, ProgramInfo>& programs, std::optional<Pid> networkPid,
                        const std::map<std::uint16_t, SdtService>* services = nullptr);

// What an elementary stream carries: its stream_type, or for data streams the
// data_broadcast_id ("MPE (User private 0x90)").
std::string describeStream(const ElementaryStream& es);

// "prog 1" or "prog 1 ""News"""
std::string programLabel(std::uint16_t program, const std::map<std::uint16_t, SdtService>* services);

} // namespace vid::core

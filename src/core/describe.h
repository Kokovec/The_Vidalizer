#pragma once

#include "core/analyzer.h"

#include <map>
#include <optional>
#include <string>

namespace vid::core {

// Short human-readable description of what a PID carries, e.g. "PAT",
// "PMT 1", "H.264/AVC (prog 1)", "SDT/BAT (DVB)". Empty if unknown.
std::string describePid(Pid pid, const std::map<std::uint16_t, ProgramInfo>& programs,
                        std::optional<Pid> networkPid);

} // namespace vid::core

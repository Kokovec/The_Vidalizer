#pragma once

#include "core/types.h"

#include <array>
#include <optional>
#include <string>

namespace vid::core {

// ETSI TR 101 290 indicators. Only Priority 1 is implemented so far.
enum class Indicator : std::uint8_t {
    TsSyncLoss,           // 1.1
    SyncByteError,        // 1.2
    PatError,             // 1.3 (PAT_error_2)
    ContinuityCountError, // 1.4
    PmtError,             // 1.5 (PMT_error_2)
    PidError,             // 1.6
    Count
};

inline constexpr std::size_t kIndicatorCount = static_cast<std::size_t>(Indicator::Count);

struct IndicatorInfo {
    const char* id;   // "1.1"
    const char* name; // "TS_sync_loss"
    int priority;
};

inline constexpr std::array<IndicatorInfo, kIndicatorCount> kIndicatorInfo{{
    {"1.1", "TS_sync_loss", 1},
    {"1.2", "Sync_byte_error", 1},
    {"1.3", "PAT_error", 1},
    {"1.4", "Continuity_count_error", 1},
    {"1.5", "PMT_error", 1},
    {"1.6", "PID_error", 1},
}};

inline const IndicatorInfo& info(Indicator i) { return kIndicatorInfo[static_cast<std::size_t>(i)]; }

struct IndicatorStats {
    std::uint64_t count = 0;
    std::optional<Time> lastTime;
};

struct ErrorEvent {
    Time time{0};
    Indicator indicator{};
    std::optional<Pid> pid;
    std::string detail;
};

} // namespace vid::core

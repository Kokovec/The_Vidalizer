#pragma once

#include "core/types.h"

#include <array>
#include <optional>
#include <string>

namespace vid::core {

// ETSI TR 101 290 indicators: Priority 1 and 2 (Priority 3 to come).
enum class Indicator : std::uint8_t {
    TsSyncLoss,            // 1.1
    SyncByteError,         // 1.2
    PatError,              // 1.3 (PAT_error_2)
    ContinuityCountError,  // 1.4
    PmtError,              // 1.5 (PMT_error_2)
    PidError,              // 1.6
    TransportError,        // 2.1
    CrcError,              // 2.2
    PcrRepetitionError,    // 2.3a
    PcrDiscontinuityError, // 2.3b
    PcrAccuracyError,      // 2.4
    PtsError,              // 2.5
    CatError,              // 2.6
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
    {"2.1", "Transport_error", 2},
    {"2.2", "CRC_error", 2},
    {"2.3a", "PCR_repetition_error", 2},
    {"2.3b", "PCR_discontinuity_indicator_error", 2},
    {"2.4", "PCR_accuracy_error", 2},
    {"2.5", "PTS_error", 2},
    {"2.6", "CAT_error", 2},
}};

inline const IndicatorInfo& info(Indicator i) { return kIndicatorInfo[static_cast<std::size_t>(i)]; }

struct IndicatorStats {
    std::uint64_t count = 0;
    std::optional<Time> lastTime;
};

// One detected error (every occurrence).
struct ErrorEvent {
    Time time{0};
    Indicator indicator{};
    std::optional<Pid> pid;
    std::string detail;
};

// An alarm is the state of one indicator (+ PID): raised by the first error,
// cleared when the condition ends or after a quiet period.
enum class AlarmTransition : std::uint8_t { Raised, Cleared };

struct AlarmEvent {
    AlarmTransition transition{};
    Indicator indicator{};
    std::optional<Pid> pid;
    Time time{0};        // when this transition happened
    Time raisedAt{0};    // when the alarm was raised
    Time lastError{0};   // time of the most recent error
    std::uint64_t errors = 0; // errors counted while the alarm was active
    std::string detail;  // the first error's detail
};

struct ActiveAlarm {
    Indicator indicator{};
    std::optional<Pid> pid;
    Time raisedAt{0};
    Time lastError{0};
    std::uint64_t errors = 0;
    std::string detail;
};

} // namespace vid::core

#pragma once

#include "core/types.h"

#include <array>
#include <optional>
#include <string>

namespace vid::core {

// ETSI TR 101 290 indicators: Priority 1, 2 and 3 (3.3, 3.9 and 3.10, which need a
// T-STD buffer model, are not implemented), PES checks that aren't part of
// TR 101 290 ("priority" 4), and content checks on the decoded pictures and sound
// ("priority" 5; reported from outside the analyzer, see Analyzer::raiseContent).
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
    NitActualError,        // 3.1a
    NitOtherError,         // 3.1b
    SiRepetitionError,     // 3.2
    UnreferencedPid,       // 3.4a
    SdtActualError,        // 3.5a
    SdtOtherError,         // 3.5b
    EitActualError,        // 3.6a
    EitOtherError,         // 3.6b
    EitPfError,            // 3.6c
    RstError,              // 3.7
    TdtError,              // 3.8
    PesLengthError,        // PES.1 (not TR 101 290)
    PesStartError,         // PES.2 (not TR 101 290)
    PtsDtsError,           // PES.3 (not TR 101 290)
    BlackPicture,          // C.1 (content)
    FrozenPicture,         // C.2 (content)
    AudioSilence,          // C.3 (content)
    LoudnessError,         // C.4 (content)
    CaptionsMissing,       // C.5 (content)
    Count
};

inline constexpr std::size_t kIndicatorCount = static_cast<std::size_t>(Indicator::Count);

struct IndicatorInfo {
    const char* id;   // "1.1"
    const char* name; // "TS_sync_loss"
    int priority; // 1-3, kPesChecks or kContentChecks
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
    {"3.1a", "NIT_actual_error", 3},
    {"3.1b", "NIT_other_error", 3},
    {"3.2", "SI_repetition_error", 3},
    {"3.4a", "Unreferenced_PID", 3},
    {"3.5a", "SDT_actual_error", 3},
    {"3.5b", "SDT_other_error", 3},
    {"3.6a", "EIT_actual_error", 3},
    {"3.6b", "EIT_other_error", 3},
    {"3.6c", "EIT_PF_error", 3},
    {"3.7", "RST_error", 3},
    {"3.8", "TDT_error", 3},
    {"PES.1", "PES_packet_length_error", 4},
    {"PES.2", "PES_start_code_error", 4},
    {"PES.3", "PTS_DTS_order_error", 4},
    {"C.1", "Black_picture", 5},
    {"C.2", "Frozen_picture", 5},
    {"C.3", "Audio_silence", 5},
    {"C.4", "Loudness_error", 5},
    {"C.5", "Captions_missing", 5},
}};
inline constexpr int kPesChecks = 4;     // the "priority" of the PES checks
inline constexpr int kContentChecks = 5; // ... and of the content checks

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

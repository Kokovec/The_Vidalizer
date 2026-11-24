#pragma once
// SCTE 35 cue messages: splice_info_section (table_id 0xFC) on PIDs with stream_type
// 0x86. Parsed for display (ad breaks, program boundaries): splice_insert, time_signal
// and segmentation_descriptors in full, other commands by name.

#include "core/types.h"

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace vid::core {

struct SpliceSegmentation {        // segmentation_descriptor (tag 0x02, "CUEI")
    std::uint32_t eventId = 0;
    bool cancel = false;
    std::uint8_t typeId = 0;       // segmentation_type_id
    std::optional<std::int64_t> duration; // 90 kHz
    std::uint8_t upidType = 0;
    std::string upid;              // printable, or hex
    std::uint8_t segmentNum = 0, segmentsExpected = 0;
};

struct SpliceInfo {
    std::uint8_t commandType = 0;  // 0x00 null, 0x04 schedule, 0x05 insert, 0x06 time_signal, 0x07 bandwidth, 0xFF private
    bool encrypted = false;        // the command and descriptors can't be read
    std::int64_t ptsAdjustment = 0;
    std::uint16_t tier = 0xFFF;
    // splice_insert
    std::optional<std::uint32_t> eventId;
    bool cancel = false;
    bool outOfNetwork = false;     // true: a break starts (out); false: back to the network (in)
    bool programSplice = true;
    bool immediate = false;
    std::optional<std::int64_t> breakDuration; // 90 kHz
    bool autoReturn = false;
    std::uint16_t uniqueProgramId = 0;
    std::uint8_t availNum = 0, availsExpected = 0;
    // splice_insert / time_signal: when, 90 kHz with pts_adjustment applied (33 bits)
    std::optional<std::int64_t> spliceTime;
    std::size_t scheduleEvents = 0; // splice_schedule
    std::vector<SpliceSegmentation> segmentations;
};

// One cue message as received: when, on which PID, and what it says.
struct CueEvent {
    Time time{0};
    Pid pid = 0;
    std::optional<SpliceInfo> info; // unset: malformed (see summary)
    std::string summary;             // describeSplice(), or why it couldn't be read
    // Seconds from the program's latest PCR to the splice time (the pre-roll), when both are known.
    std::optional<double> preRoll;
};

// Parses a whole splice_info_section (CRC already checked by the caller). Nullopt with
// `error` set if it's malformed.
std::optional<SpliceInfo> parseSpliceInfo(std::span<const std::uint8_t> section, std::string* error = nullptr);

const char* spliceCommandName(std::uint8_t type);         // "splice_insert"
const char* segmentationTypeName(std::uint8_t typeId);    // "Provider Advertisement Start", or ""
// One line: "splice_insert #1234 OUT, break 30.0 s (auto return)", "time_signal: Program Start ..."
std::string describeSplice(const SpliceInfo& s);

} // namespace vid::core

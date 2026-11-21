#pragma once

#include "core/types.h"

#include <optional>
#include <span>
#include <vector>

namespace vid::core {

struct SectionHeader {
    std::uint8_t tableId = 0;
    bool syntaxIndicator = false;
    std::uint16_t sectionLength = 0;
    // Present only when syntaxIndicator is set:
    std::uint16_t tableIdExtension = 0;
    std::uint8_t version = 0;
    bool currentNext = false;
    std::uint8_t sectionNumber = 0;
    std::uint8_t lastSectionNumber = 0;
};

std::optional<SectionHeader> parseSectionHeader(std::span<const std::uint8_t> section);
bool sectionCrcValid(std::span<const std::uint8_t> section);

struct PatEntry {
    std::uint16_t programNumber = 0;
    Pid pid = 0; // PMT PID, or network PID when programNumber == 0
};

struct Pat {
    std::uint16_t transportStreamId = 0;
    std::uint8_t version = 0;
    std::vector<PatEntry> entries; // includes the network PID entry, if any
};

struct ElementaryStream {
    std::uint8_t streamType = 0;
    Pid pid = 0;
    std::vector<std::uint8_t> descriptors;
};

struct Pmt {
    std::uint16_t programNumber = 0;
    std::uint8_t version = 0;
    Pid pcrPid = kNullPid;
    std::vector<std::uint8_t> programDescriptors;
    std::vector<ElementaryStream> streams;
};

// Parse one PAT / PMT section. The CRC is not checked here.
std::optional<Pat> parsePatSection(std::span<const std::uint8_t> section);
std::optional<Pmt> parsePmtSection(std::span<const std::uint8_t> section);

const char* streamTypeName(std::uint8_t streamType);
// MPEG-1/2, MPEG-4 part 2, H.264, HEVC, VVC and similar video stream_types.
bool isVideoStreamType(std::uint8_t streamType);
// MPEG-1/2 audio, AAC (ADTS, LATM), MPEG-4 audio, AC-3 and E-AC-3 (ATSC stream_types).
bool isAudioStreamType(std::uint8_t streamType);

} // namespace vid::core

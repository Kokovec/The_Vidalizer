#pragma once

#include "core/types.h"

#include <optional>
#include <span>
#include <string>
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

// DVB SDT (EN 300 468): one service and what its service_descriptor says.
struct SdtService {
    std::uint16_t serviceId = 0;
    bool eitSchedule = false;         // EIT_schedule_flag: EIT schedule for it is in this TS
    bool eitPresentFollowing = false; // EIT_present_following_flag: EIT p/f for it is in this TS
    std::optional<std::uint8_t> serviceType;
    std::string provider; // UTF-8
    std::string name;     // UTF-8
};

struct Sdt {
    std::uint16_t transportStreamId = 0;
    std::uint16_t originalNetworkId = 0;
    std::uint8_t version = 0;
    std::vector<SdtService> services;
};

// Parse one PAT / PMT / SDT section. The CRC is not checked here.
std::optional<Pat> parsePatSection(std::span<const std::uint8_t> section);
std::optional<Pmt> parsePmtSection(std::span<const std::uint8_t> section);
std::optional<Sdt> parseSdtSection(std::span<const std::uint8_t> section); // table_id 0x42 or 0x46

// DVB text (EN 300 468 Annex A) to UTF-8: the default table (treated as Latin), the
// ISO/IEC 8859 selectors, UTF-8 (0x15) and UCS-2 (0x11). Control codes are dropped.
std::string dvbTextToUtf8(std::span<const std::uint8_t> text);
const char* serviceTypeName(std::uint8_t serviceType);
// data_broadcast_id from a data_broadcast_id_descriptor (tag 0x66) in a descriptor loop.
std::optional<std::uint16_t> findDataBroadcastId(std::span<const std::uint8_t> descriptors);

const char* streamTypeName(std::uint8_t streamType);
// MPEG-1/2, MPEG-4 part 2, H.264, HEVC, VVC and similar video stream_types.
bool isVideoStreamType(std::uint8_t streamType);
// MPEG-1/2 audio, AAC (ADTS, LATM), MPEG-4 audio, AC-3 and E-AC-3 (ATSC stream_types).
bool isAudioStreamType(std::uint8_t streamType);

// The audio coding of an elementary stream: from its stream_type, or for PES
// private data (0x06, as DVB carries AC-3, E-AC-3, DTS, AC-4 and some AAC) from its
// descriptors (EN 300 468 Annex D, or a registration descriptor).
enum class AudioCoding : std::uint8_t { None, Mpeg, AacAdts, AacLatm, Ac3, Eac3, Dts, Ac4, Opus, Smpte302m, MpegH, Other };
AudioCoding audioCoding(const ElementaryStream& es);
const char* audioCodingName(AudioCoding c); // "MPEG audio", "AAC", "AC-3", ...
inline bool isAudioStream(const ElementaryStream& es) { return audioCoding(es) != AudioCoding::None; }

} // namespace vid::core

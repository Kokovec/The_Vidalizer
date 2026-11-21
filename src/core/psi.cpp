#include "core/psi.h"

#include "core/crc32.h"

namespace vid::core {

namespace {
constexpr std::size_t kLongHeader = 8; // table_id .. last_section_number
constexpr std::size_t kCrcSize = 4;

std::uint16_t read13(const std::uint8_t* p) { return static_cast<std::uint16_t>(((p[0] & 0x1F) << 8) | p[1]); }
std::uint16_t read12(const std::uint8_t* p) { return static_cast<std::uint16_t>(((p[0] & 0x0F) << 8) | p[1]); }
std::uint16_t read16(const std::uint8_t* p) { return static_cast<std::uint16_t>((p[0] << 8) | p[1]); }
} // namespace

std::optional<SectionHeader> parseSectionHeader(std::span<const std::uint8_t> s)
{
    if (s.size() < 3) return std::nullopt;
    SectionHeader h;
    h.tableId = s[0];
    h.syntaxIndicator = (s[1] & 0x80) != 0;
    h.sectionLength = read12(&s[1]);
    if (s.size() < 3u + h.sectionLength) return std::nullopt;
    if (h.syntaxIndicator) {
        if (s.size() < kLongHeader + kCrcSize) return std::nullopt;
        h.tableIdExtension = read16(&s[3]);
        h.version = (s[5] >> 1) & 0x1F;
        h.currentNext = (s[5] & 0x01) != 0;
        h.sectionNumber = s[6];
        h.lastSectionNumber = s[7];
    }
    return h;
}

bool sectionCrcValid(std::span<const std::uint8_t> s)
{
    return s.size() >= kCrcSize && crc32Mpeg2(s) == 0;
}

std::optional<Pat> parsePatSection(std::span<const std::uint8_t> s)
{
    const auto h = parseSectionHeader(s);
    if (!h || h->tableId != 0x00 || !h->syntaxIndicator) return std::nullopt;
    const std::size_t end = 3u + h->sectionLength - kCrcSize;
    if ((end - kLongHeader) % 4 != 0) return std::nullopt;

    Pat pat;
    pat.transportStreamId = h->tableIdExtension;
    pat.version = h->version;
    for (std::size_t i = kLongHeader; i + 4 <= end; i += 4)
        pat.entries.push_back({read16(&s[i]), read13(&s[i + 2])});
    return pat;
}

std::optional<Pmt> parsePmtSection(std::span<const std::uint8_t> s)
{
    const auto h = parseSectionHeader(s);
    if (!h || h->tableId != 0x02 || !h->syntaxIndicator) return std::nullopt;
    const std::size_t end = 3u + h->sectionLength - kCrcSize;
    if (end < kLongHeader + 4) return std::nullopt;

    Pmt pmt;
    pmt.programNumber = h->tableIdExtension;
    pmt.version = h->version;
    pmt.pcrPid = read13(&s[8]);
    const std::size_t progInfoLen = read12(&s[10]);
    std::size_t i = kLongHeader + 4;
    if (i + progInfoLen > end) return std::nullopt;
    pmt.programDescriptors.assign(s.begin() + i, s.begin() + i + progInfoLen);
    i += progInfoLen;

    while (i + 5 <= end) {
        ElementaryStream es;
        es.streamType = s[i];
        es.pid = read13(&s[i + 1]);
        const std::size_t esInfoLen = read12(&s[i + 3]);
        i += 5;
        if (i + esInfoLen > end) return std::nullopt;
        es.descriptors.assign(s.begin() + i, s.begin() + i + esInfoLen);
        i += esInfoLen;
        pmt.streams.push_back(std::move(es));
    }
    return pmt;
}

bool isVideoStreamType(std::uint8_t t)
{
    switch (t) {
    case 0x01: case 0x02: case 0x10: case 0x1B: case 0x1F: case 0x20: case 0x24: case 0x33: case 0x42: case 0xD1: case 0xEA:
        return true;
    default:
        return false;
    }
}

bool isAudioStreamType(std::uint8_t t)
{
    switch (t) {
    case 0x03: case 0x04: case 0x0F: case 0x11: case 0x1C: case 0x81: case 0x87:
        return true;
    default:
        return false;
    }
}

const char* streamTypeName(std::uint8_t t)
{
    switch (t) {
    case 0x01: return "MPEG-1 Video";
    case 0x02: return "MPEG-2 Video";
    case 0x03: return "MPEG-1 Audio";
    case 0x04: return "MPEG-2 Audio";
    case 0x05: return "Private sections";
    case 0x06: return "PES private data";
    case 0x0F: return "AAC (ADTS)";
    case 0x10: return "MPEG-4 Visual";
    case 0x11: return "AAC (LATM)";
    case 0x15: return "Metadata (PES)";
    case 0x1B: return "H.264/AVC";
    case 0x24: return "H.265/HEVC";
    case 0x33: return "H.266/VVC";
    case 0x81: return "AC-3";
    case 0x86: return "SCTE-35";
    case 0x87: return "E-AC-3";
    default: return t >= 0x80 ? "User private" : "Reserved";
    }
}

} // namespace vid::core

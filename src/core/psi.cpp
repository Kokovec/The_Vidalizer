#include "core/psi.h"

#include "core/crc32.h"

#include <string_view>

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

namespace {

void appendUtf8(std::string& out, std::uint32_t cp)
{
    if (cp < 0x80) {
        out += static_cast<char>(cp);
    } else if (cp < 0x800) {
        out += static_cast<char>(0xC0 | (cp >> 6));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    } else {
        out += static_cast<char>(0xE0 | (cp >> 12));
        out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (cp & 0x3F));
    }
}

// One byte of a single-byte DVB table: `iso8859` = 0 for the default (ISO 6937,
// treated as Latin-1, which covers plain text), else the 8859 part.
void appendSingleByte(std::string& out, std::uint8_t b, int iso8859)
{
    if (b < 0x20) return;
    if (b >= 0x80 && b <= 0x9F) { // DVB control codes: 0x8A is a line break
        if (b == 0x8A) out += ' ';
        return;
    }
    if (iso8859 == 5 && b >= 0xA1 && b != 0xAD && b != 0xF0 && b != 0xFD) { // Cyrillic
        appendUtf8(out, 0x0400u + (b - 0xA0u));
        return;
    }
    appendUtf8(out, b); // Latin-1 (exact for 8859-1, an approximation for the others)
}

} // namespace

std::string dvbTextToUtf8(std::span<const std::uint8_t> t)
{
    std::string out;
    if (t.empty()) return out;
    int iso8859 = 0;
    std::size_t i = 0;
    const std::uint8_t first = t[0];
    if (first >= 0x01 && first <= 0x0B) { // ISO 8859-5 .. 8859-15
        iso8859 = first + 4;
        i = 1;
    } else if (first == 0x10 && t.size() >= 3) { // ISO 8859-N, N in the next two bytes
        iso8859 = (t[1] << 8) | t[2];
        i = 3;
    } else if (first == 0x11) { // UCS-2 big-endian
        for (i = 1; i + 1 < t.size(); i += 2) {
            const std::uint32_t cp = (std::uint32_t{t[i]} << 8) | t[i + 1];
            if (cp >= 0x20 && (cp < 0xE080 || cp > 0xE09F)) appendUtf8(out, cp);
        }
        return out;
    } else if (first == 0x15) { // UTF-8
        out.assign(t.begin() + 1, t.end());
        std::erase_if(out, [](char c) { return static_cast<unsigned char>(c) < 0x20; });
        return out;
    } else if (first < 0x20) { // other tables (Korean, Chinese, ...): keep the ASCII
        for (i = 1; i < t.size(); ++i)
            if (t[i] >= 0x20 && t[i] < 0x80) out += static_cast<char>(t[i]);
        return out;
    }
    for (; i < t.size(); ++i) appendSingleByte(out, t[i], iso8859);
    return out;
}

std::optional<Sdt> parseSdtSection(std::span<const std::uint8_t> s)
{
    const auto h = parseSectionHeader(s);
    if (!h || (h->tableId != 0x42 && h->tableId != 0x46) || !h->syntaxIndicator) return std::nullopt;
    const std::size_t end = 3u + h->sectionLength - kCrcSize;
    if (end < kLongHeader + 3) return std::nullopt;

    Sdt sdt;
    sdt.transportStreamId = h->tableIdExtension;
    sdt.version = h->version;
    sdt.originalNetworkId = read16(&s[8]);
    std::size_t i = kLongHeader + 3; // original_network_id, reserved
    while (i + 5 <= end) {
        SdtService svc;
        svc.serviceId = read16(&s[i]);
        svc.eitSchedule = (s[i + 2] & 0x02) != 0;
        svc.eitPresentFollowing = (s[i + 2] & 0x01) != 0;
        const std::size_t descLen = read12(&s[i + 3]);
        i += 5;
        if (i + descLen > end) return std::nullopt;
        for (std::size_t d = i; d + 2 <= i + descLen;) {
            const std::uint8_t tag = s[d];
            const std::size_t len = s[d + 1];
            if (d + 2 + len > i + descLen) break;
            if (tag == 0x48 && len >= 3) { // service_descriptor
                const std::uint8_t* p = &s[d + 2];
                svc.serviceType = p[0];
                const std::size_t providerLen = p[1];
                if (2 + providerLen < len) {
                    svc.provider = dvbTextToUtf8(std::span(p + 2, providerLen));
                    const std::size_t nameLen = p[2 + providerLen];
                    if (3 + providerLen + nameLen <= len)
                        svc.name = dvbTextToUtf8(std::span(p + 3 + providerLen, nameLen));
                }
            }
            d += 2 + len;
        }
        i += descLen;
        sdt.services.push_back(std::move(svc));
    }
    return sdt;
}

std::optional<std::uint16_t> findDataBroadcastId(std::span<const std::uint8_t> d)
{
    for (std::size_t i = 0; i + 2 <= d.size();) {
        const std::size_t len = d[i + 1];
        if (i + 2 + len > d.size()) break;
        if (d[i] == 0x66 && len >= 2) return static_cast<std::uint16_t>((d[i + 2] << 8) | d[i + 3]);
        i += 2 + len;
    }
    return std::nullopt;
}

const char* serviceTypeName(std::uint8_t t)
{
    switch (t) {
    case 0x01: return "TV";
    case 0x02: return "radio";
    case 0x03: return "teletext";
    case 0x04: return "NVOD reference";
    case 0x05: return "NVOD time-shifted";
    case 0x06: return "mosaic";
    case 0x07: return "FM radio";
    case 0x0A: return "radio (advanced codec)";
    case 0x0C: return "data broadcast";
    case 0x10: return "DVB MHP";
    case 0x11: return "HD TV (MPEG-2)";
    case 0x16: return "SD TV (advanced codec)";
    case 0x19: return "HD TV (advanced codec)";
    case 0x1F: return "UHD TV (HEVC)";
    case 0x20: return "UHD TV (HEVC, HDR)";
    default: return "other";
    }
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

AudioCoding audioCoding(const ElementaryStream& es)
{
    switch (es.streamType) {
    case 0x03: case 0x04: return AudioCoding::Mpeg;
    case 0x0F: return AudioCoding::AacAdts;
    case 0x11: return AudioCoding::AacLatm;
    case 0x1C: return AudioCoding::Other; // MPEG-4 audio without transport syntax
    case 0x2D: case 0x2E: return AudioCoding::MpegH; // MHAS main / auxiliary
    case 0x81: return AudioCoding::Ac3;   // ATSC
    case 0x87: return AudioCoding::Eac3;  // ATSC
    case 0x06: break;
    default: return AudioCoding::None;
    }
    const auto& d = es.descriptors;
    AudioCoding registered = AudioCoding::None;
    for (std::size_t i = 0; i + 2 <= d.size();) {
        const std::uint8_t tag = d[i];
        const std::size_t len = d[i + 1];
        if (i + 2 + len > d.size()) break;
        const std::uint8_t* body = d.data() + i + 2;
        i += 2 + len;
        switch (tag) {
        case 0x6A: return AudioCoding::Ac3;
        case 0x7A: return AudioCoding::Eac3;
        case 0x7B: return AudioCoding::Dts;
        case 0x7C: return AudioCoding::AacAdts;
        case 0x7F:
            if (len >= 1 && body[0] == 0x15) return AudioCoding::Ac4; // AC-4 extension descriptor
            break;
        case 0x05: // registration_descriptor; a DVB descriptor, if any, is more specific
            if (len >= 4 && registered == AudioCoding::None) {
                const std::string_view id(reinterpret_cast<const char*>(body), 4);
                if (id == "AC-3") registered = AudioCoding::Ac3;
                else if (id == "EAC3") registered = AudioCoding::Eac3;
                else if (id == "DTS1" || id == "DTS2" || id == "DTS3") registered = AudioCoding::Dts;
                else if (id == "Opus") registered = AudioCoding::Opus;
                else if (id == "BSSD") registered = AudioCoding::Smpte302m;
            }
            break;
        default: break;
        }
    }
    return registered;
}

const char* audioCodingName(AudioCoding c)
{
    switch (c) {
    case AudioCoding::None: return "none";
    case AudioCoding::Mpeg: return "MPEG audio";
    case AudioCoding::AacAdts: return "AAC (ADTS)";
    case AudioCoding::AacLatm: return "AAC (LATM)";
    case AudioCoding::Ac3: return "AC-3";
    case AudioCoding::Eac3: return "E-AC-3";
    case AudioCoding::Dts: return "DTS";
    case AudioCoding::Ac4: return "AC-4";
    case AudioCoding::Opus: return "Opus";
    case AudioCoding::Smpte302m: return "SMPTE 302M";
    case AudioCoding::MpegH: return "MPEG-H 3D Audio";
    case AudioCoding::Other: return "MPEG-4 audio";
    }
    return "?";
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
    case 0x07: return "MHEG";
    case 0x08: return "DSM-CC (H.222.0 Annex A)";
    case 0x09: return "H.222.1";
    case 0x0A: return "DSM-CC multiprotocol encapsulation";
    case 0x0B: return "DSM-CC U-N messages";
    case 0x0C: return "DSM-CC stream descriptors";
    case 0x0D: return "DSM-CC sections";
    case 0x0E: return "Auxiliary";
    case 0x0F: return "AAC (ADTS)";
    case 0x10: return "MPEG-4 Visual";
    case 0x11: return "AAC (LATM)";
    case 0x12: return "MPEG-4 SL (PES)";
    case 0x13: return "MPEG-4 SL (sections)";
    case 0x14: return "DSM-CC synchronized download";
    case 0x15: return "Metadata (PES)";
    case 0x16: return "Metadata (sections)";
    case 0x1C: return "MPEG-4 audio";
    case 0x1B: return "H.264/AVC";
    case 0x24: return "H.265/HEVC";
    case 0x2D: return "MPEG-H 3D Audio (MHAS main)";
    case 0x2E: return "MPEG-H 3D Audio (MHAS auxiliary)";
    case 0x33: return "H.266/VVC";
    case 0x81: return "AC-3";
    case 0x86: return "SCTE-35";
    case 0x87: return "E-AC-3";
    default: return t >= 0x80 ? "User private" : "Reserved";
    }
}

} // namespace vid::core

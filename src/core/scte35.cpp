#include "core/scte35.h"

#include <format>

namespace vid::core {

namespace {

constexpr std::int64_t kPtsMask = (std::int64_t{1} << 33) - 1;

// A bounds-checked big-endian reader; any read past the end sets `bad`.
struct Reader {
    std::span<const std::uint8_t> d;
    std::size_t pos = 0;
    bool bad = false;

    bool has(std::size_t n) const { return !bad && pos + n <= d.size(); }
    std::uint64_t bytes(std::size_t n)
    {
        if (!has(n)) {
            bad = true;
            return 0;
        }
        std::uint64_t v = 0;
        for (std::size_t i = 0; i < n; ++i) v = (v << 8) | d[pos + i];
        pos += n;
        return v;
    }
    std::uint8_t u8() { return static_cast<std::uint8_t>(bytes(1)); }
    void skip(std::size_t n)
    {
        if (!has(n)) bad = true;
        else pos += n;
    }
};

// splice_time(): time_specified_flag, then 33 bits of PTS (5 bytes) or 1 byte.
std::optional<std::int64_t> spliceTime(Reader& r)
{
    const std::uint8_t first = r.u8();
    if (!(first & 0x80)) return std::nullopt;
    const std::uint64_t rest = r.bytes(4);
    return static_cast<std::int64_t>((std::uint64_t{first & 0x01u} << 32) | rest);
}

std::string upidText(std::uint8_t type, std::span<const std::uint8_t> u)
{
    bool printable = !u.empty();
    for (const auto c : u) printable = printable && c >= 0x20 && c < 0x7F;
    // URI, ISAN text forms, ADI, EIDR text...: show as text when it is text.
    if (printable && type != 0x08 && type != 0x0C) return std::string(u.begin(), u.end());
    std::string hex;
    for (const auto c : u) hex += std::format("{:02X}", c);
    return hex;
}

std::string seconds(std::int64_t ticks) { return std::format("{:.1f} s", static_cast<double>(ticks) / 90'000.0); }

} // namespace

const char* spliceCommandName(std::uint8_t type)
{
    switch (type) {
    case 0x00: return "splice_null";
    case 0x04: return "splice_schedule";
    case 0x05: return "splice_insert";
    case 0x06: return "time_signal";
    case 0x07: return "bandwidth_reservation";
    case 0xFF: return "private_command";
    }
    return "reserved command";
}

const char* segmentationTypeName(std::uint8_t t)
{
    switch (t) {
    case 0x00: return "Not Indicated";
    case 0x01: return "Content Identification";
    case 0x02: return "Call Ad Server";
    case 0x10: return "Program Start";
    case 0x11: return "Program End";
    case 0x12: return "Program Early Termination";
    case 0x13: return "Program Breakaway";
    case 0x14: return "Program Resumption";
    case 0x15: return "Program Runover Planned";
    case 0x16: return "Program Runover Unplanned";
    case 0x17: return "Program Overlap Start";
    case 0x18: return "Program Blackout Override";
    case 0x19: return "Program Start - In Progress";
    case 0x20: return "Chapter Start";
    case 0x21: return "Chapter End";
    case 0x22: return "Break Start";
    case 0x23: return "Break End";
    case 0x24: return "Opening Credit Start";
    case 0x25: return "Opening Credit End";
    case 0x26: return "Closing Credit Start";
    case 0x27: return "Closing Credit End";
    case 0x30: return "Provider Advertisement Start";
    case 0x31: return "Provider Advertisement End";
    case 0x32: return "Distributor Advertisement Start";
    case 0x33: return "Distributor Advertisement End";
    case 0x34: return "Provider Placement Opportunity Start";
    case 0x35: return "Provider Placement Opportunity End";
    case 0x36: return "Distributor Placement Opportunity Start";
    case 0x37: return "Distributor Placement Opportunity End";
    case 0x38: return "Provider Overlay Placement Opportunity Start";
    case 0x39: return "Provider Overlay Placement Opportunity End";
    case 0x3A: return "Distributor Overlay Placement Opportunity Start";
    case 0x3B: return "Distributor Overlay Placement Opportunity End";
    case 0x3C: return "Provider Promo Start";
    case 0x3D: return "Provider Promo End";
    case 0x3E: return "Distributor Promo Start";
    case 0x3F: return "Distributor Promo End";
    case 0x40: return "Unscheduled Event Start";
    case 0x41: return "Unscheduled Event End";
    case 0x42: return "Alternate Content Opportunity Start";
    case 0x43: return "Alternate Content Opportunity End";
    case 0x44: return "Provider Ad Block Start";
    case 0x45: return "Provider Ad Block End";
    case 0x46: return "Distributor Ad Block Start";
    case 0x47: return "Distributor Ad Block End";
    case 0x50: return "Network Start";
    case 0x51: return "Network End";
    }
    return "";
}

std::optional<SpliceInfo> parseSpliceInfo(std::span<const std::uint8_t> section, std::string* error)
{
    auto fail = [&](const char* why) -> std::optional<SpliceInfo> {
        if (error) *error = why;
        return std::nullopt;
    };
    if (section.size() < 3 || section[0] != 0xFC) return fail("not a splice_info_section");
    const std::size_t length = ((section[1] & 0x0Fu) << 8) | section[2];
    if (3 + length > section.size() || length < 4) return fail("section_length beyond the data");
    Reader r{section.subspan(0, 3 + length - 4), 3}; // up to the CRC_32

    SpliceInfo s;
    r.u8(); // protocol_version
    const std::uint8_t b = r.u8();
    s.encrypted = (b & 0x80) != 0;
    s.ptsAdjustment = static_cast<std::int64_t>((std::uint64_t{b & 0x01u} << 32) | r.bytes(4));
    r.u8(); // cw_index
    const std::uint32_t tierAndLength = static_cast<std::uint32_t>(r.bytes(3));
    s.tier = static_cast<std::uint16_t>(tierAndLength >> 12);
    const std::size_t commandLength = tierAndLength & 0xFFF;
    s.commandType = r.u8();
    if (r.bad) return fail("too short for its header");
    if (s.encrypted) return s; // the rest is encrypted

    const std::size_t commandStart = r.pos;
    auto adjusted = [&](std::optional<std::int64_t> t) -> std::optional<std::int64_t> {
        if (!t) return t;
        return (*t + s.ptsAdjustment) & kPtsMask;
    };
    switch (s.commandType) {
    case 0x05: { // splice_insert
        s.eventId = static_cast<std::uint32_t>(r.bytes(4));
        s.cancel = (r.u8() & 0x80) != 0;
        if (s.cancel) break;
        const std::uint8_t f = r.u8();
        s.outOfNetwork = (f & 0x80) != 0;
        s.programSplice = (f & 0x40) != 0;
        const bool durationFlag = (f & 0x20) != 0;
        s.immediate = (f & 0x10) != 0;
        if (s.programSplice && !s.immediate) s.spliceTime = adjusted(spliceTime(r));
        if (!s.programSplice) {
            const std::uint8_t components = r.u8();
            for (int i = 0; i < components && !r.bad; ++i) {
                r.u8(); // component_tag
                if (!s.immediate) {
                    const auto t = adjusted(spliceTime(r));
                    if (!s.spliceTime) s.spliceTime = t; // the first component's
                }
            }
        }
        if (durationFlag) {
            const std::uint8_t d = r.u8();
            s.autoReturn = (d & 0x80) != 0;
            s.breakDuration = static_cast<std::int64_t>((std::uint64_t{d & 0x01u} << 32) | r.bytes(4));
        }
        s.uniqueProgramId = static_cast<std::uint16_t>(r.bytes(2));
        s.availNum = r.u8();
        s.availsExpected = r.u8();
        break;
    }
    case 0x06: // time_signal
        s.spliceTime = adjusted(spliceTime(r));
        break;
    case 0x04: // splice_schedule: counted only
        s.scheduleEvents = r.u8();
        if (commandLength != 0xFFF) r.pos = commandStart + commandLength;
        break;
    case 0x00: // splice_null
    case 0x07: // bandwidth_reservation
        break;
    default: // private or reserved: skip by its length
        if (commandLength == 0xFFF) return fail("a command of unknown length");
        r.skip(commandLength);
        break;
    }
    if (r.bad) return fail("command cut short");
    // splice_command_length (0xFFF in old streams: unknown) says where the descriptors start.
    if (commandLength != 0xFFF) {
        if (commandStart + commandLength > r.d.size()) return fail("splice_command_length beyond the section");
        r.pos = commandStart + commandLength;
    }

    const std::size_t loopLength = static_cast<std::size_t>(r.bytes(2));
    if (r.bad || !r.has(loopLength)) return fail("descriptor_loop_length beyond the section");
    const std::size_t loopEnd = r.pos + loopLength;
    while (r.pos + 2 <= loopEnd) {
        const std::uint8_t tag = r.u8();
        const std::size_t len = r.u8();
        if (r.pos + len > loopEnd) return fail("a descriptor beyond the loop");
        const std::size_t end = r.pos + len;
        if (tag == 0x02 && len >= 9 && r.bytes(4) == 0x43554549) { // segmentation_descriptor, "CUEI"
            Reader d{r.d.subspan(0, end), r.pos};
            SpliceSegmentation g;
            g.eventId = static_cast<std::uint32_t>(d.bytes(4));
            g.cancel = (d.u8() & 0x80) != 0;
            if (!g.cancel) {
                const std::uint8_t f = d.u8();
                const bool programSegmentation = (f & 0x80) != 0;
                const bool durationFlag = (f & 0x40) != 0;
                if (!programSegmentation) d.skip(std::size_t{d.u8()} * 6);
                if (durationFlag) g.duration = static_cast<std::int64_t>(d.bytes(5));
                g.upidType = d.u8();
                const std::size_t upidLength = d.u8();
                if (d.has(upidLength)) g.upid = upidText(g.upidType, d.d.subspan(d.pos, upidLength));
                d.skip(upidLength);
                g.typeId = d.u8();
                g.segmentNum = d.u8();
                g.segmentsExpected = d.u8();
            }
            if (!d.bad) s.segmentations.push_back(std::move(g));
        }
        r.pos = end;
    }
    return s;
}

std::string describeSplice(const SpliceInfo& s)
{
    std::string out = spliceCommandName(s.commandType);
    if (s.encrypted) return out + " (encrypted)";
    if (s.commandType == 0x05 && s.eventId) {
        out += std::format(" #{}", *s.eventId);
        if (s.cancel) return out + " cancelled";
        out += s.outOfNetwork ? " OUT" : " IN";
        if (s.immediate) out += ", immediate";
        if (s.breakDuration) out += ", break " + seconds(*s.breakDuration) + (s.autoReturn ? " (auto return)" : "");
        if (s.availsExpected) out += std::format(", avail {}/{}", s.availNum, s.availsExpected);
    } else if (s.commandType == 0x04) {
        out += std::format(", {} event{}", s.scheduleEvents, s.scheduleEvents == 1 ? "" : "s");
    }
    for (const auto& g : s.segmentations) {
        out += std::format("; seg #{}", g.eventId);
        if (g.cancel) {
            out += " cancelled";
            continue;
        }
        const char* name = segmentationTypeName(g.typeId);
        out += *name ? std::format(" {}", name) : std::format(" type 0x{:02X}", g.typeId);
        if (g.duration) out += ", " + seconds(*g.duration);
        if (g.segmentsExpected)
            out += std::format(", segment {}/{}", g.segmentNum, g.segmentsExpected);
        else if (g.segmentNum)
            out += std::format(", segment {}", g.segmentNum);
        if (!g.upid.empty()) out += std::format(", UPID 0x{:02X} {}", g.upidType, g.upid);
    }
    return out;
}

} // namespace vid::core

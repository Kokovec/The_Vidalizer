#include "core/si.h"

#include "core/psi.h"

#include <format>

namespace vid::core {

namespace {

constexpr std::size_t kLongHeader = 8; // table_id .. last_section_number
constexpr std::size_t kCrcSize = 4;

std::uint16_t read12(const std::uint8_t* p) { return static_cast<std::uint16_t>(((p[0] & 0x0F) << 8) | p[1]); }
std::uint16_t read16(const std::uint8_t* p) { return static_cast<std::uint16_t>((p[0] << 8) | p[1]); }
std::uint32_t read32(const std::uint8_t* p)
{
    return (std::uint32_t{p[0]} << 24) | (std::uint32_t{p[1]} << 16) | (std::uint32_t{p[2]} << 8) | p[3];
}

// `digits` BCD digits starting at the high nibble of p[0].
std::uint64_t bcd(const std::uint8_t* p, int digits)
{
    std::uint64_t v = 0;
    for (int i = 0; i < digits; ++i) v = v * 10 + ((i % 2 == 0 ? p[i / 2] >> 4 : p[i / 2]) & 0x0F);
    return v;
}

// Calls f(tag, body) for each descriptor in a loop.
template <class F>
void forEachDescriptor(std::span<const std::uint8_t> loop, F f)
{
    for (std::size_t i = 0; i + 2 <= loop.size();) {
        const std::size_t len = loop[i + 1];
        if (i + 2 + len > loop.size()) return;
        f(loop[i], loop.subspan(i + 2, len));
        i += 2 + len;
    }
}

std::string ipv4(const std::uint8_t* p) { return std::format("{}.{}.{}.{}", p[0], p[1], p[2], p[3]); }

std::string ipv6(const std::uint8_t* p)
{
    std::string s;
    for (int i = 0; i < 8; ++i) s += std::format("{}{:x}", i ? ":" : "", read16(p + 2 * i));
    return s;
}

std::string mac(const std::uint8_t* p)
{
    return std::format("{:02x}:{:02x}:{:02x}:{:02x}:{:02x}:{:02x}", p[0], p[1], p[2], p[3], p[4], p[5]);
}

const char* codeRate(int v)
{
    static const char* kRates[] = {"1/2", "2/3", "3/4", "5/6", "7/8"};
    return v >= 0 && v < 5 ? kRates[v] : "?";
}

const char* fecInner(int v)
{
    static const char* kFec[] = {"not defined", "1/2", "2/3", "3/4", "5/6", "7/8", "8/9", "3/5", "4/5", "9/10"};
    return v >= 0 && v < 10 ? kFec[v] : (v == 15 ? "none" : "?");
}

} // namespace

// ---------------------------------------------------------------------------
// NIT
// ---------------------------------------------------------------------------

std::optional<std::string> describeDeliveryDescriptor(std::uint8_t tag, std::span<const std::uint8_t> b)
{
    if (tag == 0x5A && b.size() >= 7) { // terrestrial
        const double mhz = static_cast<double>(read32(b.data())) * 10.0 / 1e6;
        static const char* kBandwidth[] = {"8 MHz", "7 MHz", "6 MHz", "5 MHz"};
        static const char* kConstellation[] = {"QPSK", "16-QAM", "64-QAM", "?"};
        static const char* kGuard[] = {"1/32", "1/16", "1/8", "1/4"};
        static const char* kMode[] = {"2k", "8k", "4k", "?"};
        const int bw = b[4] >> 5;
        const bool timeSlicing = (b[4] & 0x08) == 0; // 0 = used
        const bool mpeFec = (b[4] & 0x04) == 0;      // 0 = used
        const int hierarchy = (b[5] >> 3) & 0x07;
        std::string s = std::format("DVB-T {:.3f} MHz, {}, {}, code rate {}", mhz, bw < 4 ? kBandwidth[bw] : "?",
                                    kConstellation[b[5] >> 6], codeRate(b[5] & 0x07));
        if ((hierarchy & 0x03) != 0) s += std::format(" (LP {})", codeRate(b[6] >> 5));
        s += std::format(", guard {}, {}", kGuard[(b[6] >> 3) & 0x03], kMode[(b[6] >> 1) & 0x03]);
        if (timeSlicing) s += ", time slicing";
        if (mpeFec) s += ", MPE-FEC";
        return s;
    }
    if (tag == 0x43 && b.size() >= 11) { // satellite
        const double ghz = static_cast<double>(bcd(b.data(), 8)) / 1e5;
        const double position = static_cast<double>(bcd(b.data() + 4, 4)) / 10.0;
        const bool east = (b[6] & 0x80) != 0;
        static const char* kPolarization[] = {"H", "V", "L", "R"};
        static const char* kModulation[] = {"auto", "QPSK", "8PSK", "16-QAM"};
        static const char* kRollOff[] = {"0.35", "0.25", "0.20", "?"};
        const bool s2 = (b[6] & 0x04) != 0;
        const double symbolRate = static_cast<double>(bcd(b.data() + 7, 7)) / 1e4;
        std::string s = std::format("{} {:.3f} GHz {}, {:.1f}°{}, {}, {:.3f} Msym/s, FEC {}", s2 ? "DVB-S2" : "DVB-S", ghz,
                                    kPolarization[(b[6] >> 5) & 0x03], position, east ? "E" : "W",
                                    kModulation[b[6] & 0x03], symbolRate, fecInner(b[10] & 0x0F));
        if (s2) s += std::format(", roll-off {}", kRollOff[(b[6] >> 3) & 0x03]);
        return s;
    }
    if (tag == 0x44 && b.size() >= 11) { // cable
        const double mhz = static_cast<double>(bcd(b.data(), 8)) / 1e4;
        static const char* kModulation[] = {"?", "16-QAM", "32-QAM", "64-QAM", "128-QAM", "256-QAM"};
        const double symbolRate = static_cast<double>(bcd(b.data() + 7, 7)) / 1e4;
        return std::format("DVB-C {:.4f} MHz, {}, {:.4f} Msym/s, FEC {}", mhz, b[6] <= 5 ? kModulation[b[6]] : "?",
                           symbolRate, fecInner(b[10] & 0x0F));
    }
    return std::nullopt;
}

std::optional<Nit> parseNitSection(std::span<const std::uint8_t> s)
{
    const auto h = parseSectionHeader(s);
    if (!h || (h->tableId != 0x40 && h->tableId != 0x41) || !h->syntaxIndicator) return std::nullopt;
    const std::size_t end = 3u + h->sectionLength - kCrcSize;
    if (end < kLongHeader + 4) return std::nullopt;

    Nit nit;
    nit.networkId = h->tableIdExtension;
    nit.version = h->version;
    nit.sectionNumber = h->sectionNumber;
    nit.lastSectionNumber = h->lastSectionNumber;
    std::size_t i = kLongHeader;
    const std::size_t netLen = read12(&s[i]);
    i += 2;
    if (i + netLen + 2 > end) return std::nullopt;
    bool privateSpecifier = false; // in the current descriptor loop
    auto noteIsdb = [&](std::uint8_t tag) {
        if (tag == 0x5F) privateSpecifier = true;
        else if (!privateSpecifier && (tag == 0xFA || tag == 0xFB || tag == 0xFE || tag == 0xCD))
            nit.isdbDescriptors = true;
    };
    forEachDescriptor(s.subspan(i, netLen), [&](std::uint8_t tag, std::span<const std::uint8_t> body) {
        noteIsdb(tag);
        if (tag == 0x40) nit.name = dvbTextToUtf8(body); // network_name_descriptor
    });
    i += netLen;
    const std::size_t loopLen = read12(&s[i]);
    i += 2;
    const std::size_t loopEnd = std::min(end, i + loopLen);
    while (i + 6 <= loopEnd) {
        NitTransportStream ts;
        ts.transportStreamId = read16(&s[i]);
        ts.originalNetworkId = read16(&s[i + 2]);
        const std::size_t descLen = read12(&s[i + 4]);
        i += 6;
        if (i + descLen > loopEnd) break;
        privateSpecifier = false;
        forEachDescriptor(s.subspan(i, descLen), [&](std::uint8_t tag, std::span<const std::uint8_t> body) {
            noteIsdb(tag);
            if (ts.delivery.empty())
                if (auto d = describeDeliveryDescriptor(tag, body)) ts.delivery = *d;
        });
        i += descLen;
        nit.transportStreams.push_back(std::move(ts));
    }
    return nit;
}

// ---------------------------------------------------------------------------
// INT
// ---------------------------------------------------------------------------

std::optional<IpMacTable> parseIntSection(std::span<const std::uint8_t> s)
{
    const auto h = parseSectionHeader(s);
    if (!h || h->tableId != 0x4C || !h->syntaxIndicator) return std::nullopt;
    const std::size_t end = 3u + h->sectionLength - kCrcSize;
    if (end < kLongHeader + 6) return std::nullopt;

    IpMacTable t;
    t.actionType = static_cast<std::uint8_t>(h->tableIdExtension >> 8);
    t.version = h->version;
    t.sectionNumber = h->sectionNumber;
    t.lastSectionNumber = h->lastSectionNumber;
    t.platformId = (std::uint32_t{s[8]} << 16) | (std::uint32_t{s[9]} << 8) | s[10];
    std::size_t i = 12; // after processing_order
    const std::size_t platLen = read12(&s[i]);
    i += 2;
    if (i + platLen > end) return std::nullopt;
    forEachDescriptor(s.subspan(i, platLen), [&](std::uint8_t tag, std::span<const std::uint8_t> body) {
        if (body.size() < 3) return;
        if (tag == 0x0C) t.platformName = dvbTextToUtf8(body.subspan(3)); // after ISO_639_language_code
        if (tag == 0x0D) t.providerName = dvbTextToUtf8(body.subspan(3));
    });
    i += platLen;

    while (i + 2 <= end) {
        IntEntry e;
        const std::size_t targetLen = read12(&s[i]);
        i += 2;
        if (i + targetLen + 2 > end) break;
        forEachDescriptor(s.subspan(i, targetLen), [&](std::uint8_t tag, std::span<const std::uint8_t> b) {
            switch (tag) {
            case 0x0F: // target_IP_slash
                for (std::size_t k = 0; k + 5 <= b.size(); k += 5) e.targets.push_back(std::format("{}/{}", ipv4(&b[k]), b[k + 4]));
                break;
            case 0x10: // target_IP_source_slash
                for (std::size_t k = 0; k + 10 <= b.size(); k += 10)
                    e.targets.push_back(std::format("{}/{} from {}/{}", ipv4(&b[k + 5]), b[k + 9], ipv4(&b[k]), b[k + 4]));
                break;
            case 0x09: // target_IP_address: mask, then addresses
                for (std::size_t k = 4; k + 4 <= b.size(); k += 4)
                    e.targets.push_back(std::format("{} (mask {})", ipv4(&b[k]), b.size() >= 4 ? ipv4(b.data()) : "?"));
                break;
            case 0x11: // target_IPv6_slash
                for (std::size_t k = 0; k + 17 <= b.size(); k += 17) e.targets.push_back(std::format("{}/{}", ipv6(&b[k]), b[k + 16]));
                break;
            case 0x08: // target_MAC_address: mask, then addresses
                for (std::size_t k = 6; k + 6 <= b.size(); k += 6) e.targets.push_back("MAC " + mac(&b[k]));
                break;
            default: e.targets.push_back(std::format("target descriptor 0x{:02X}", tag)); break;
            }
        });
        i += targetLen;
        const std::size_t opLen = read12(&s[i]);
        i += 2;
        if (i + opLen > end) break;
        forEachDescriptor(s.subspan(i, opLen), [&](std::uint8_t tag, std::span<const std::uint8_t> b) {
            if (tag == 0x13 && b.size() >= 9) { // IP/MAC_stream_location
                e.location = IntStreamLocation{read16(&b[0]), read16(&b[2]), read16(&b[4]), read16(&b[6]), b[8]};
            } else if (tag == 0x77 && b.size() >= 3) { // time_slice_fec_identifier
                static const int kFrameKbits[] = {512, 1024, 1536, 2048};
                static const int kRateKbps[] = {16, 32, 64, 128, 256, 512, 1024, 2048};
                IntTimeSlice ts;
                ts.timeSlicing = (b[0] & 0x80) != 0;
                ts.mpeFec = (b[0] >> 5) & 0x03;
                const int frame = b[0] & 0x07;
                ts.frameSizeKbits = frame < 4 ? kFrameKbits[frame] : 0;
                ts.frameRows = frame < 4 ? 256 * (frame + 1) : 0;
                ts.maxBurstDuration = b[1];
                const int rate = b[2] >> 4;
                ts.maxAverageRateKbps = rate < 8 ? kRateKbps[rate] : 0;
                ts.timeSliceFecId = b[2] & 0x0F;
                e.timeSlice = ts;
            }
        });
        i += opLen;
        t.entries.push_back(std::move(e));
    }
    return t;
}

std::string describeTimeSlice(const IntTimeSlice& t)
{
    std::string s = t.timeSlicing ? "time slicing" : "no time slicing";
    s += t.mpeFec == 1 ? ", MPE-FEC RS(255,191,64)" : t.mpeFec == 0 ? ", no MPE-FEC" : ", MPE-FEC (reserved)";
    if (t.frameSizeKbits) s += std::format(", frame {} kbit/{} rows", t.frameSizeKbits, t.frameRows);
    s += std::format(", max burst {} ms", (t.maxBurstDuration + 1) * 20);
    if (t.maxAverageRateKbps) s += std::format(", max {} kbit/s", t.maxAverageRateKbps);
    return s;
}

const char* siStandardName(SiStandard s)
{
    switch (s) {
    case SiStandard::Dvb: return "DVB";
    case SiStandard::Atsc: return "ATSC";
    case SiStandard::Isdb: return "ISDB";
    case SiStandard::None: return "none";
    case SiStandard::Unknown: break;
    }
    return "not yet known";
}

} // namespace vid::core

#pragma once
// DVB SI beyond PSI: the NIT (network name, delivery systems) and the INT
// (IP/MAC Notification Table, EN 301 192: which IP streams a service carries).

#include "core/types.h"

#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace vid::core {

// ---- NIT (EN 300 468) -------------------------------------------------------

struct NitTransportStream {
    std::uint16_t transportStreamId = 0;
    std::uint16_t originalNetworkId = 0;
    std::string delivery; // a readable summary of its delivery system descriptor, if any
};

struct Nit {
    std::uint16_t networkId = 0;
    std::uint8_t version = 0;
    std::uint8_t sectionNumber = 0, lastSectionNumber = 0;
    std::string name; // network_name_descriptor
    std::vector<NitTransportStream> transportStreams;
    // ISDB descriptors (ARIB STD-B10: terrestrial delivery 0xFA, partial reception
    // 0xFB, system management 0xFE, TS information 0xCD) not under a DVB
    // private_data_specifier, which would make them a DVB operator's own.
    bool isdbDescriptors = false;
};

// One NIT section (table_id 0x40 actual or 0x41 other). The CRC is not checked here.
std::optional<Nit> parseNitSection(std::span<const std::uint8_t> section);

// "DVB-T 586.000 MHz, 8 MHz, QPSK, code rate 2/3, guard 1/4, 8k, time slicing, MPE-FEC"
// from a terrestrial (0x5A), satellite (0x43) or cable (0x44) delivery system descriptor.
std::optional<std::string> describeDeliveryDescriptor(std::uint8_t tag, std::span<const std::uint8_t> body);

// The network as accumulated from NIT actual sections.
struct NetworkInfo {
    std::uint16_t networkId = 0;
    std::uint8_t version = 0;
    std::string name;
    std::map<std::uint16_t, NitTransportStream> transportStreams; // by transport_stream_id
};

// ---- INT (EN 301 192) -------------------------------------------------------

struct IntTimeSlice {
    bool timeSlicing = false;
    int mpeFec = 0;           // 0 = none, 1 = Reed-Solomon(255, 191, 64)
    int frameSizeKbits = 0;   // MPE-FEC frame
    int frameRows = 0;
    int maxBurstDuration = 0; // raw value: (value + 1) * 20 ms
    int maxAverageRateKbps = 0;
    int timeSliceFecId = 0;
};

struct IntStreamLocation {
    std::uint16_t networkId = 0;
    std::uint16_t originalNetworkId = 0;
    std::uint16_t transportStreamId = 0;
    std::uint16_t serviceId = 0;
    std::uint8_t componentTag = 0;
};

// One target/operational loop pair ("device" in some tools).
struct IntEntry {
    std::vector<std::string> targets; // "232.0.3.1/32", "10.0.0.1/32 from 1.2.3.4/32", "MAC 00:..", ...
    std::optional<IntStreamLocation> location;
    std::optional<IntTimeSlice> timeSlice;
};

struct IpMacTable {
    Pid pid = 0;
    std::uint32_t platformId = 0;
    std::uint8_t actionType = 0;
    std::uint8_t version = 0;
    std::uint8_t sectionNumber = 0, lastSectionNumber = 0;
    std::string platformName;
    std::string providerName;
    std::vector<IntEntry> entries;
};

// One INT section (table_id 0x4C). The CRC is not checked here.
std::optional<IpMacTable> parseIntSection(std::span<const std::uint8_t> section);

std::string describeTimeSlice(const IntTimeSlice& t); // "time slicing, MPE-FEC RS(255,191,64), 2048 kbit frame, ..."

// The service information standard a stream follows, judged from the tables it
// carries (never from what's missing alone).
enum class SiStandard : std::uint8_t {
    Unknown, // no evidence yet, and not long enough to say there is none
    Dvb,     // NIT, EIT, TDT/TOT or RST (an SDT alone doesn't count: ffmpeg writes one)
    Atsc,    // PSIP on PID 0x1FFB, or a "GA94" registration descriptor in a PMT
    Isdb,    // ISDB/ARIB: a BIT on PID 0x0024 (ISDB also carries DVB-style NIT/SDT/EIT)
    None,    // no DVB, ATSC or ISDB service information
};
const char* siStandardName(SiStandard s); // "DVB", "ATSC", "ISDB", "none", "not yet known"

} // namespace vid::core

#pragma once

#include "core/types.h"

#include <optional>
#include <span>

namespace vid::core {

struct AdaptationField {
    bool present = false;
    std::uint8_t length = 0;
    bool discontinuity = false;
    bool randomAccess = false;
    bool esPriority = false;
    std::optional<std::uint64_t> pcr; // 27 MHz units (base * 300 + extension)
};

// A parsed view of one 188-byte TS packet. `payload` points into the source buffer.
struct TsPacket {
    bool transportError = false;
    bool pusi = false; // payload_unit_start_indicator
    bool priority = false;
    Pid pid = 0;
    std::uint8_t scrambling = 0;      // transport_scrambling_control
    std::uint8_t adaptationCtrl = 0;  // adaptation_field_control
    std::uint8_t cc = 0;              // continuity_counter
    bool malformed = false;           // adaptation_field_length out of range
    AdaptationField af;
    std::span<const std::uint8_t> payload;

    bool hasPayload() const { return (adaptationCtrl & 0x1) != 0; }
    bool hasAdaptation() const { return (adaptationCtrl & 0x2) != 0; }
};

// Parses a packet. `data` must hold at least 188 bytes; the sync byte is not checked here.
TsPacket parsePacket(std::span<const std::uint8_t> data);

} // namespace vid::core

#pragma once

#include <cstdint>
#include <span>

namespace vid::core {

// CRC-32/MPEG-2 (poly 0x04C11DB7, init 0xFFFFFFFF, no reflection, no final xor).
// Running it over a whole PSI section including its CRC_32 field yields 0 if valid.
std::uint32_t crc32Mpeg2(std::span<const std::uint8_t> data);

} // namespace vid::core

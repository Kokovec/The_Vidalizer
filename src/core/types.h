#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>

namespace vid::core {

using Time = std::chrono::nanoseconds; // stream time since the analysis started
using Pid = std::uint16_t;

inline constexpr Pid kPatPid = 0x0000;
inline constexpr Pid kNullPid = 0x1FFF;
inline constexpr std::size_t kTsPacketSize = 188;
inline constexpr std::uint8_t kSyncByte = 0x47;

} // namespace vid::core

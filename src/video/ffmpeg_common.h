#pragma once
// Shared FFmpeg helpers for the video and audio decoders (internal to vidalizer_video).

#include <cstdint>
#include <string>

namespace vid::video::detail {

// Sends FFmpeg's log to the core logger (debug level, at most 10 lines/s). Once per process.
void initFfmpeg();
std::string errorText(int averror);
// A 33-bit PES timestamp (90 kHz) from its 5 bytes.
std::int64_t readTimestamp(const std::uint8_t* p);

} // namespace vid::video::detail

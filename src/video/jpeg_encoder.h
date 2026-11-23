#pragma once
// Encodes decoded pictures as JPEG (FFmpeg's MJPEG encoder), scaled down to a maximum
// width, for showing video in a browser. Not thread-safe: one encoder per thread.

#include "video/video_decoder.h"

#include <cstdint>
#include <memory>
#include <vector>

namespace vid::video {

class JpegEncoder {
public:
    JpegEncoder();
    ~JpegEncoder();
    JpegEncoder(const JpegEncoder&) = delete;
    JpegEncoder& operator=(const JpegEncoder&) = delete;

    // `maxWidth` 0 keeps the size; the display aspect ratio is applied (non-square
    // pixels, e.g. 720x576 16:9, come out at their shown shape). `quality` 1-31,
    // lower is better (FFmpeg qscale). Returns false (and an empty `out`) on failure.
    bool encode(const Picture& picture, int maxWidth, int quality, std::vector<std::uint8_t>& out);

private:
    struct State;
    std::unique_ptr<State> s_;
};

} // namespace vid::video

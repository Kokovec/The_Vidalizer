#pragma once
// Decodes one video PID of a transport stream (MPEG-1/2, H.264, HEVC) on its own
// thread with FFmpeg, keeping only the newest picture for display. No UI code.

#include "core/types.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <vector>

namespace vid::video {

enum class Codec : std::uint8_t { None, Mpeg1, Mpeg2, H264, Hevc };
// The codec for a PMT stream_type, or None if it isn't a video type we decode.
Codec codecForStreamType(std::uint8_t streamType);
const char* codecName(Codec c);

// A decoded picture as 8-bit 4:2:0 planes (other formats are converted).
struct Picture {
    int width = 0;
    int height = 0;
    double displayAspect = 0.0; // width / height on screen, from the sample aspect ratio
    bool bt709 = false;         // else BT.601
    bool fullRange = false;     // else limited (16-235)
    bool interlaced = false;
    bool keyFrame = false;
    bool corrupt = false;       // the decoder concealed errors in this picture
    std::uint64_t number = 0;   // pictures decoded so far
    std::optional<std::int64_t> pts; // 90 kHz
    std::vector<std::uint8_t> y, u, v; // pitch = width, (width + 1) / 2
};

struct DecoderStats {
    Codec codec = Codec::None;
    std::optional<core::Pid> pid;
    std::string profile;     // "High, level 4.0"
    std::string pixelFormat; // as decoded, e.g. "yuv420p10le"
    int width = 0;
    int height = 0;
    double displayAspect = 0.0;
    bool interlaced = false;
    double framesPerSecond = 0.0; // pictures decoded per second of wall-clock time
    std::uint64_t pesPackets = 0;
    std::uint64_t frames = 0;
    std::uint64_t keyFrames = 0;
    std::uint64_t corruptFrames = 0;
    std::uint64_t decodeErrors = 0; // packets the decoder rejected
    std::uint64_t overflows = 0;    // times the input queue overflowed and was dropped
    std::string lastError;
};

class VideoDecoder {
public:
    VideoDecoder();
    ~VideoDecoder();
    VideoDecoder(const VideoDecoder&) = delete;
    VideoDecoder& operator=(const VideoDecoder&) = delete;

    // Starts decoding `pid` (resets everything). Returns false if the stream type
    // isn't a video type we decode.
    bool start(core::Pid pid, std::uint8_t streamType);
    void stop(); // stops decoding and forgets the picture
    std::optional<core::Pid> pid() const;

    // A TS packet (188 bytes) from the input; packets of other PIDs are ignored.
    // Thread-safe and quick: the work happens on the decoder thread.
    void pushPacket(std::span<const std::uint8_t> packet, core::Pid pid);
    // The input ended: drain the pictures the parser and decoder still hold (frame
    // threading keeps several in flight). The last PES, unterminated, is dropped:
    // it may be cut mid-frame.
    void endOfStream();

    // Moves the newest picture into `out` if there is one newer than the last
    // taken. `out`'s buffers are reused.
    bool takePicture(Picture& out);
    DecoderStats stats() const;

    static constexpr std::size_t kMaxQueueBytes = 32u << 20;

private:
    struct Codecs; // FFmpeg state, decoder thread only
    void threadMain();
    void configure(Codecs& c, core::Pid pid, Codec codec);
    void processPacket(Codecs& c, const std::uint8_t* packet);
    void processPes(Codecs& c);
    void decode(Codecs& c, const std::uint8_t* data, std::size_t size, std::optional<std::int64_t> pts,
                std::optional<std::int64_t> dts);
    void receiveFrames(Codecs& c);
    void flush(Codecs& c);
    void drain(Codecs& c);

    std::atomic<int> activePid_{-1};

    mutable std::mutex mutex_; // queue, requests
    std::condition_variable wake_;
    std::vector<std::uint8_t> queue_;
    bool resync_ = false;
    bool drain_ = false;
    bool stopThread_ = false;
    struct Request {
        core::Pid pid;
        Codec codec;
    };
    std::optional<Request> request_; // configure (or nullopt with clear_ = stop)
    bool clear_ = false;
    std::uint64_t generation_ = 0;

    mutable std::mutex pictureMutex_; // front_, stats_
    Picture front_;
    bool fresh_ = false;
    DecoderStats stats_;

    std::thread thread_;
};

} // namespace vid::video

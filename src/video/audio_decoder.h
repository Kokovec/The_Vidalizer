#pragma once
// Decodes one audio PID of a transport stream (MPEG-1/2 audio, AAC in ADTS or LATM,
// AC-3, E-AC-3) on its own thread with FFmpeg, into interleaved float samples with
// their PTS. Playing them is the front end's job. No UI code.

#include "core/psi.h"
#include "core/types.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <vector>

namespace vid::video {

// Decoded audio: whole frames, interleaved float samples in [-1, 1].
struct AudioChunk {
    int sampleRate = 0;
    int channels = 0;
    std::optional<std::int64_t> pts; // 90 kHz (33 bits), of the first sample
    std::vector<float> samples;      // frames * channels
    std::size_t frames() const { return channels > 0 ? samples.size() / static_cast<std::size_t>(channels) : 0; }
    // 90 kHz ticks the chunk lasts.
    std::int64_t duration() const
    {
        return sampleRate > 0 ? static_cast<std::int64_t>(frames()) * 90'000 / sampleRate : 0;
    }
};

struct AudioStats {
    core::AudioCoding coding = core::AudioCoding::None;
    std::optional<core::Pid> pid;
    int sampleRate = 0;
    int channels = 0;
    std::string layout;  // "stereo", "5.1(side)", ...
    std::string profile; // "LC", "HE-AAC", ...
    std::int64_t bitrate = 0;
    std::uint64_t pesPackets = 0;
    std::uint64_t frames = 0;       // audio frames decoded
    std::uint64_t decodeErrors = 0; // frames the decoder rejected
    std::uint64_t overflows = 0;    // times the input queue overflowed and was dropped
    std::uint64_t dropped = 0;      // decoded chunks dropped because nobody took them
    std::string lastError;
};

class AudioDecoder {
public:
    AudioDecoder();
    ~AudioDecoder();
    AudioDecoder(const AudioDecoder&) = delete;
    AudioDecoder& operator=(const AudioDecoder&) = delete;

    // Whether this coding has a decoder here (MPEG audio, AAC, AC-3, E-AC-3).
    static bool canDecode(core::AudioCoding coding);

    // Starts decoding `pid` (resets everything). False if the coding can't be decoded.
    bool start(core::Pid pid, core::AudioCoding coding);
    void stop(); // stops decoding and drops what was decoded
    std::optional<core::Pid> pid() const;

    // A TS packet (188 bytes); packets of other PIDs are ignored. Thread-safe and quick.
    void pushPacket(std::span<const std::uint8_t> packet, core::Pid pid);

    // Moves the audio decoded so far to the end of `out`.
    void takeChunks(std::vector<AudioChunk>& out);
    AudioStats stats() const;

    static constexpr std::size_t kMaxQueueBytes = 4u << 20;
    // Decoded audio nobody takes (no one playing) is dropped beyond this.
    static constexpr std::int64_t kMaxPendingTicks = 2 * 90'000;

private:
    struct Codecs; // FFmpeg state, decoder thread only
    void threadMain();
    void configure(Codecs& c, core::Pid pid, core::AudioCoding coding);
    void processPacket(Codecs& c, const std::uint8_t* packet);
    void processPes(Codecs& c);
    void decode(Codecs& c, const std::uint8_t* data, std::size_t size, std::optional<std::int64_t> pts);
    void receiveFrames(Codecs& c);

    std::atomic<int> activePid_{-1};

    mutable std::mutex mutex_; // queue_, requests
    std::condition_variable wake_;
    std::vector<std::uint8_t> queue_;
    bool resync_ = false;
    bool stopThread_ = false;
    struct Request {
        core::Pid pid;
        core::AudioCoding coding;
    };
    std::optional<Request> request_;
    bool clear_ = false;

    mutable std::mutex outMutex_; // pending_, pendingTicks_, stats_
    std::deque<AudioChunk> pending_;
    std::int64_t pendingTicks_ = 0;
    AudioStats stats_;

    std::thread thread_;
};

} // namespace vid::video

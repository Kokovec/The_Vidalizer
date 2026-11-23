#pragma once
// Audio levels for meters: per channel peak, RMS and peak hold (dBFS), how long each
// channel has been silent, and samples at full scale. Measured in 100 ms blocks of
// samples, so it's the same whether the audio arrives in real time or faster. Not
// thread-safe.

#include "video/audio_decoder.h"

#include <cstdint>
#include <deque>
#include <vector>

namespace vid::video {

class AudioMeter {
public:
    static constexpr double kBlockSeconds = 0.1;
    static constexpr double kSilenceDb = -60.0; // a channel quieter than this (RMS of a block) is silent
    static constexpr double kFloorDb = -120.0;  // reported instead of -inf

    struct Channel {
        double peakDb = kFloorDb; // highest |sample|, last 200 ms
        double rmsDb = kFloorDb;  // last 300 ms
        double holdDb = kFloorDb; // highest peak, last 2 s
        double silentFor = 0.0;   // seconds below kSilenceDb, up to now
    };
    struct Reading {
        int sampleRate = 0;
        std::vector<Channel> channels;
        std::uint64_t clipped = 0; // samples at or beyond full scale, since the start
        double seconds = 0.0;      // audio measured since the start
    };

    void feed(const AudioChunk& chunk);
    Reading read() const;
    void reset();

private:
    struct Block {
        std::vector<float> peak;    // per channel
        std::vector<double> sumSq;  // per channel
        std::size_t frames = 0;
    };
    void finishBlock();

    int rate_ = 0;
    int channels_ = 0;
    std::size_t blockFrames_ = 0;
    Block current_;
    std::deque<Block> done_; // newest last, the last kKeepBlocks
    std::vector<double> silentFrames_;
    std::uint64_t clipped_ = 0;
    std::uint64_t frames_ = 0;
    static constexpr std::size_t kKeepBlocks = 20; // 2 s
};

} // namespace vid::video

#pragma once
// Audio levels for meters: per channel peak, RMS and peak hold (dBFS), how long each
// channel has been silent, samples at full scale, and loudness (ITU-R BS.1770-4 /
// EBU R128: momentary, short-term, integrated, and integrated over a recent window).
// Measured in 100 ms blocks of samples, so it's the same whether the audio arrives in
// real time or faster. Not thread-safe.

#include "video/audio_decoder.h"

#include <array>
#include <cstdint>
#include <deque>
#include <optional>
#include <vector>

namespace vid::video {

class AudioMeter {
public:
    static constexpr double kBlockSeconds = 0.1;
    static constexpr double kSilenceDb = -60.0;    // a channel quieter than this (RMS of a block) is silent
    static constexpr double kFloorDb = -120.0;     // reported instead of -inf
    static constexpr double kAbsoluteGate = -70.0; // LUFS: BS.1770 gating blocks below this don't count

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
        // Loudness, LUFS. Unset until there's enough audio, or when it is all below
        // the absolute gate (silence).
        std::optional<double> momentary;  // last 400 ms
        std::optional<double> shortTerm;  // last 3 s
        std::optional<double> integrated; // gated, since the start
        std::optional<double> recent;     // gated, over the last loudnessWindow (once that much was measured)
    };

    // `loudnessWindow`: seconds of the "recent" gated loudness (the content checks' window).
    explicit AudioMeter(double loudnessWindow = 30.0);

    void feed(const AudioChunk& chunk);
    Reading read() const;
    void reset();

    // BS.1770 channel weights for a channel count in FFmpeg's default order: 5.1 and
    // 7.1 have the LFE (excluded) fourth and surrounds weighted 1.41; anything else 1.0.
    static std::vector<double> channelWeights(int channels);

private:
    struct Block {
        std::vector<float> peak;   // per channel
        std::vector<double> sumSq; // per channel
        double weighted = 0.0;     // sum over channels of weight * K-weighted sample squared
        std::size_t frames = 0;
    };
    struct Biquad {
        double b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0;
    };
    struct FilterState {
        double x1 = 0, x2 = 0, y1 = 0, y2 = 0; // shelf
        double z1 = 0, z2 = 0;                 // high-pass output (its input is the shelf's)
    };
    void finishBlock();
    void startBlock();
    std::size_t windowBlocks() const;
    // Weighted mean square over the last n blocks, if that many are done.
    std::optional<double> meanSquare(std::size_t n) const;
    static std::optional<double> gated(const std::deque<double>& blocks);

    double windowSeconds_;
    int rate_ = 0;
    int channels_ = 0;
    std::size_t blockFrames_ = 0;
    Block current_;
    std::deque<Block> done_; // newest last, the last kKeepBlocks
    std::vector<double> silentFrames_;
    std::uint64_t clipped_ = 0;
    std::uint64_t frames_ = 0;
    static constexpr std::size_t kKeepBlocks = 30; // 3 s for the short-term loudness (meters use 2 s)

    // Loudness: K-weighting per channel; a 400 ms gating block every 100 ms.
    Biquad shelf_, highPass_;
    std::vector<FilterState> filters_;
    std::vector<double> weights_;
    // Integrated: a histogram of gating-block loudness, 0.1 LU bins from the absolute
    // gate up (energy sum and count per bin), so it needs no memory per block.
    static constexpr int kBins = 1000; // -70 .. +30 LUFS
    std::array<double, kBins> binEnergy_{};
    std::array<std::uint32_t, kBins> binCount_{};
    std::deque<double> recentBlocks_; // gating-block mean squares over the window
};

// Loudness (LUFS) of a weighted mean square of K-weighted samples.
double loudnessOf(double meanSquare);

} // namespace vid::video

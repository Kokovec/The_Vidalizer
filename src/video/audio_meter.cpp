#include "video/audio_meter.h"

#include <algorithm>
#include <cmath>
#include <numbers>

namespace vid::video {

namespace {

double toDb(double linear) { return linear > 0 ? std::max(AudioMeter::kFloorDb, 20.0 * std::log10(linear)) : AudioMeter::kFloorDb; }

constexpr std::size_t kGateBlocks = 4;   // 400 ms: a gating block, and the momentary loudness
constexpr std::size_t kShortBlocks = 30; // 3 s: short-term loudness

} // namespace

double loudnessOf(double meanSquare) { return meanSquare > 0 ? -0.691 + 10.0 * std::log10(meanSquare) : -1e9; }

AudioMeter::AudioMeter(double loudnessWindow) : windowSeconds_(std::max(1.0, loudnessWindow)) {}

std::vector<double> AudioMeter::channelWeights(int channels)
{
    std::vector<double> w(static_cast<std::size_t>(std::max(0, channels)), 1.0);
    if (channels == 6 || channels == 8) { // FL FR FC LFE, then surrounds
        w[3] = 0.0;
        for (std::size_t k = 4; k < w.size(); ++k) w[k] = 1.41;
    }
    return w;
}

std::size_t AudioMeter::windowBlocks() const
{
    // Gating blocks in the window: one per 100 ms, each 400 ms long.
    const auto blocks = static_cast<std::size_t>(std::lround(windowSeconds_ / kBlockSeconds));
    return blocks > kGateBlocks ? blocks - (kGateBlocks - 1) : 1;
}

void AudioMeter::reset()
{
    rate_ = channels_ = 0;
    blockFrames_ = 0;
    current_ = {};
    done_.clear();
    silentFrames_.clear();
    clipped_ = frames_ = 0;
    filters_.clear();
    weights_.clear();
    binEnergy_.fill(0);
    binCount_.fill(0);
    recentBlocks_.clear();
}

void AudioMeter::startBlock()
{
    current_ = {};
    current_.peak.assign(static_cast<std::size_t>(channels_), 0.0f);
    current_.sumSq.assign(static_cast<std::size_t>(channels_), 0.0);
}

void AudioMeter::feed(const AudioChunk& c)
{
    if (c.sampleRate <= 0 || c.channels <= 0) return;
    if (c.sampleRate != rate_ || c.channels != channels_) { // a new format: start over
        reset();
        rate_ = c.sampleRate;
        channels_ = c.channels;
        blockFrames_ = std::max<std::size_t>(1, static_cast<std::size_t>(rate_ * kBlockSeconds));
        silentFrames_.assign(static_cast<std::size_t>(channels_), 0.0);
        filters_.assign(static_cast<std::size_t>(channels_), {});
        weights_ = channelWeights(channels_);
        // BS.1770-4 K-weighting (a high shelf, then a high-pass), derived for this rate.
        const double fs = rate_;
        {
            const double f0 = 1681.974450955533, g = 3.999843853973347, q = 0.7071752369554196;
            const double k = std::tan(std::numbers::pi * f0 / fs);
            const double vh = std::pow(10.0, g / 20.0), vb = std::pow(vh, 0.4996667741545416);
            const double a0 = 1.0 + k / q + k * k;
            shelf_ = {(vh + vb * k / q + k * k) / a0, 2.0 * (k * k - vh) / a0, (vh - vb * k / q + k * k) / a0,
                      2.0 * (k * k - 1.0) / a0, (1.0 - k / q + k * k) / a0};
        }
        {
            const double f0 = 38.13547087602444, q = 0.5003270373238773;
            const double k = std::tan(std::numbers::pi * f0 / fs);
            const double a0 = 1.0 + k / q + k * k;
            highPass_ = {1.0, -2.0, 1.0, 2.0 * (k * k - 1.0) / a0, (1.0 - k / q + k * k) / a0};
        }
        startBlock();
    }
    const auto ch = static_cast<std::size_t>(channels_);
    const std::size_t frames = c.frames();
    const Biquad& s1 = shelf_;
    const Biquad& s2 = highPass_;
    for (std::size_t f = 0; f < frames; ++f) {
        const float* s = &c.samples[f * ch];
        for (std::size_t k = 0; k < ch; ++k) {
            const float a = std::fabs(s[k]);
            if (a > current_.peak[k]) current_.peak[k] = a;
            current_.sumSq[k] += static_cast<double>(s[k]) * s[k];
            if (a >= 1.0f) ++clipped_;
            if (weights_[k] == 0.0) continue;
            FilterState& st = filters_[k];
            const double x = s[k];
            const double y = s1.b0 * x + s1.b1 * st.x1 + s1.b2 * st.x2 - s1.a1 * st.y1 - s1.a2 * st.y2;
            const double z = s2.b0 * y + s2.b1 * st.y1 + s2.b2 * st.y2 - s2.a1 * st.z1 - s2.a2 * st.z2;
            st.x2 = st.x1;
            st.x1 = x;
            st.y2 = st.y1;
            st.y1 = y;
            st.z2 = st.z1;
            st.z1 = z;
            current_.weighted += weights_[k] * z * z;
        }
        if (++current_.frames == blockFrames_) finishBlock();
    }
    frames_ += frames;
}

void AudioMeter::finishBlock()
{
    for (std::size_t k = 0; k < current_.peak.size(); ++k) {
        const double rms = std::sqrt(current_.sumSq[k] / static_cast<double>(current_.frames));
        if (toDb(rms) < kSilenceDb)
            silentFrames_[k] += static_cast<double>(current_.frames);
        else
            silentFrames_[k] = 0;
    }
    done_.push_back(std::move(current_));
    while (done_.size() > kKeepBlocks) done_.pop_front();
    startBlock();

    // A gating block (the last 400 ms) every 100 ms.
    if (const auto ms = meanSquare(kGateBlocks)) {
        const double l = loudnessOf(*ms);
        if (l >= kAbsoluteGate) {
            const int bin = std::clamp(static_cast<int>((l - kAbsoluteGate) * 10.0), 0, kBins - 1);
            binEnergy_[static_cast<std::size_t>(bin)] += *ms;
            ++binCount_[static_cast<std::size_t>(bin)];
        }
        recentBlocks_.push_back(*ms);
        while (recentBlocks_.size() > windowBlocks()) recentBlocks_.pop_front();
    }
}

std::optional<double> AudioMeter::meanSquare(std::size_t n) const
{
    if (done_.size() < n) return std::nullopt;
    double sum = 0;
    std::size_t frames = 0;
    for (std::size_t i = done_.size() - n; i < done_.size(); ++i) {
        sum += done_[i].weighted;
        frames += done_[i].frames;
    }
    return frames ? sum / static_cast<double>(frames) : 0.0;
}

// BS.1770 gating: the absolute gate, then a relative gate 10 LU below the mean of what passed.
std::optional<double> AudioMeter::gated(const std::deque<double>& blocks)
{
    double sum = 0;
    std::size_t n = 0;
    for (const double ms : blocks)
        if (loudnessOf(ms) >= kAbsoluteGate) {
            sum += ms;
            ++n;
        }
    if (n == 0) return std::nullopt;
    const double relative = loudnessOf(sum / static_cast<double>(n)) - 10.0;
    sum = 0;
    n = 0;
    for (const double ms : blocks) {
        const double l = loudnessOf(ms);
        if (l >= kAbsoluteGate && l >= relative) {
            sum += ms;
            ++n;
        }
    }
    return n ? std::optional(loudnessOf(sum / static_cast<double>(n))) : std::nullopt;
}

AudioMeter::Reading AudioMeter::read() const
{
    Reading r;
    r.sampleRate = rate_;
    r.clipped = clipped_;
    r.seconds = rate_ > 0 ? static_cast<double>(frames_) / rate_ : 0.0;
    r.channels.resize(static_cast<std::size_t>(channels_));
    const std::size_t n = std::min<std::size_t>(done_.size(), 20); // meters: the last 2 s
    for (std::size_t k = 0; k < r.channels.size(); ++k) {
        Channel& out = r.channels[k];
        float peak = 0, hold = 0;
        double sumSq = 0;
        std::size_t frames = 0;
        for (std::size_t i = 0; i < n; ++i) {
            const Block& b = done_[done_.size() - 1 - i]; // newest first
            if (i < 2) peak = std::max(peak, b.peak[k]);
            if (i < 3) {
                sumSq += b.sumSq[k];
                frames += b.frames;
            }
            hold = std::max(hold, b.peak[k]);
        }
        out.peakDb = toDb(peak);
        out.holdDb = toDb(hold);
        out.rmsDb = frames ? toDb(std::sqrt(sumSq / static_cast<double>(frames))) : kFloorDb;
        out.silentFor = rate_ > 0 ? silentFrames_[k] / rate_ : 0.0;
    }

    // Momentary and short-term are ungated; below the absolute gate they read as unset.
    auto ungated = [&](std::size_t blocks) -> std::optional<double> {
        const auto ms = meanSquare(blocks);
        if (!ms) return std::nullopt;
        const double l = loudnessOf(*ms);
        return l >= kAbsoluteGate ? std::optional(l) : std::nullopt;
    };
    r.momentary = ungated(kGateBlocks);
    r.shortTerm = ungated(kShortBlocks);
    // Integrated, from the histogram (the relative gate rounded to a bin).
    double sum = 0;
    std::uint64_t count = 0;
    for (std::size_t b = 0; b < kBins; ++b) {
        sum += binEnergy_[b];
        count += binCount_[b];
    }
    if (count > 0) {
        const double relative = loudnessOf(sum / static_cast<double>(count)) - 10.0;
        const int from = std::clamp(static_cast<int>(std::ceil((relative - kAbsoluteGate) * 10.0)), 0, kBins);
        sum = 0;
        count = 0;
        for (auto b = static_cast<std::size_t>(from); b < kBins; ++b) {
            sum += binEnergy_[b];
            count += binCount_[b];
        }
        if (count > 0) r.integrated = loudnessOf(sum / static_cast<double>(count));
    }
    if (recentBlocks_.size() >= windowBlocks()) r.recent = gated(recentBlocks_);
    return r;
}

} // namespace vid::video

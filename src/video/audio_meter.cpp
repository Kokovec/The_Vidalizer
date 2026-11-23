#include "video/audio_meter.h"

#include <algorithm>
#include <cmath>

namespace vid::video {

namespace {

double toDb(double linear) { return linear > 0 ? std::max(AudioMeter::kFloorDb, 20.0 * std::log10(linear)) : AudioMeter::kFloorDb; }

} // namespace

void AudioMeter::reset()
{
    rate_ = channels_ = 0;
    blockFrames_ = 0;
    current_ = {};
    done_.clear();
    silentFrames_.clear();
    clipped_ = frames_ = 0;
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
    }
    const auto ch = static_cast<std::size_t>(channels_);
    if (current_.peak.size() != ch) {
        current_.peak.assign(ch, 0.0f);
        current_.sumSq.assign(ch, 0.0);
    }
    const std::size_t frames = c.frames();
    for (std::size_t f = 0; f < frames; ++f) {
        const float* s = &c.samples[f * ch];
        for (std::size_t k = 0; k < ch; ++k) {
            const float a = std::fabs(s[k]);
            if (a > current_.peak[k]) current_.peak[k] = a;
            current_.sumSq[k] += static_cast<double>(s[k]) * s[k];
            if (a >= 1.0f) ++clipped_;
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
    current_ = {};
    current_.peak.assign(static_cast<std::size_t>(channels_), 0.0f);
    current_.sumSq.assign(static_cast<std::size_t>(channels_), 0.0);
}

AudioMeter::Reading AudioMeter::read() const
{
    Reading r;
    r.sampleRate = rate_;
    r.clipped = clipped_;
    r.seconds = rate_ > 0 ? static_cast<double>(frames_) / rate_ : 0.0;
    r.channels.resize(static_cast<std::size_t>(channels_));
    const std::size_t n = done_.size();
    for (std::size_t k = 0; k < r.channels.size(); ++k) {
        Channel& out = r.channels[k];
        float peak = 0, hold = 0;
        double sumSq = 0;
        std::size_t frames = 0;
        for (std::size_t i = 0; i < n; ++i) {
            const Block& b = done_[n - 1 - i]; // newest first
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
    return r;
}

} // namespace vid::video

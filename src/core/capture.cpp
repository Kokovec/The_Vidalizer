#include "core/capture.h"

#include "core/log.h"

#include <algorithm>
#include <chrono>
#include <ctime>
#include <format>
#include <fstream>
#include <system_error>

namespace vid::core {

namespace {

double seconds(Time t) { return std::chrono::duration<double>(t).count(); }

std::string utf8(const std::filesystem::path& p)
{
    const auto s = p.u8string();
    return {reinterpret_cast<const char*>(s.data()), s.size()};
}

} // namespace

std::string captureFileName(const AlarmEvent& e, std::size_t sequence)
{
    const auto now = std::chrono::system_clock::now();
    const std::time_t t = std::chrono::system_clock::to_time_t(now);
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count() % 1000;
    std::string name = std::format("{:04}{:02}{:02}-{:02}{:02}{:02}-{:03}_{:03}_{}-{}", tm.tm_year + 1900, tm.tm_mon + 1,
                                   tm.tm_mday, tm.tm_hour, tm.tm_min, tm.tm_sec, ms, sequence, info(e.indicator).id,
                                   info(e.indicator).name);
    if (e.pid) name += std::format("_PID{:04X}", *e.pid);
    return name + ".ts";
}

ErrorCapture::ErrorCapture(CaptureOptions options) : options_(std::move(options)) {}

Time ErrorCapture::clipStartFor(Time trigger) const
{
    const Time base = trigger - options_.preRoll;
    if (!options_.startAtKeyFrame) return base;
    // The latest key frame at or before the plain start, within the lookback.
    for (auto it = keyFrames_.rbegin(); it != keyFrames_.rend(); ++it)
        if (*it <= base) return *it >= base - options_.keyFrameLookback ? *it : base;
    return base;
}

void ErrorCapture::trim(Time now)
{
    // Keep what a clip triggered now would need; while recording, the clip start.
    const Time keepFrom = clip_ ? clipFrom_ : clipStartFor(now);
    while (!ring_.empty() && ring_.front().time < keepFrom) ring_.pop_front();
    const std::size_t maxPackets = std::max<std::size_t>(options_.maxBufferBytes / kTsPacketSize, 1);
    while (ring_.size() > maxPackets) ring_.pop_front();
    const Time oldest = ring_.empty() ? now : ring_.front().time;
    while (!keyFrames_.empty() && keyFrames_.front() < std::min(keepFrom, oldest)) keyFrames_.pop_front();
}

void ErrorCapture::onPacket(std::span<const std::uint8_t> packet, Pid pid, Time time)
{
    if (clip_ && time >= clipEnd_) write(true); // this packet is past the post-roll
    if (packet.size() < kTsPacketSize) return;
    Entry& e = ring_.emplace_back();
    e.time = time;
    std::copy_n(packet.begin(), kTsPacketSize, e.data.begin());
    // A PES start with random_access_indicator set: a key frame, if this is video.
    const std::uint8_t* p = packet.data();
    if (options_.startAtKeyFrame && isVideo_ && (p[1] & 0x40) && (p[3] & 0x20) && p[4] > 0 && (p[5] & 0x40) &&
        isVideo_(pid))
        keyFrames_.push_back(time);
    trim(time);
}

void ErrorCapture::onAlarm(const AlarmEvent& e)
{
    if (e.transition != AlarmTransition::Raised || info(e.indicator).priority > options_.maxPriority) return;
    const auto key = std::make_pair(e.indicator, e.pid ? int{*e.pid} : -1);
    if (clip_) { // already recording: this error is in the clip too
        clip_->alarms.push_back(e);
        lastCaptured_[key] = e.time;
        return;
    }
    if (options_.sameAlarmHoldOff > Time{0}) {
        const auto it = lastCaptured_.find(key);
        if (it != lastCaptured_.end() && e.time - it->second < options_.sameAlarmHoldOff) {
            ++heldOff_;
            if (heldOffLogged_.insert(key).second) // once per alarm; the rest are only counted
                coreLog()->debug("Error capture: not capturing {} {} again within {:.0f} s (repeats are counted)",
                                 info(e.indicator).id, info(e.indicator).name, seconds(options_.sameAlarmHoldOff));
            return;
        }
    }
    if (clipCount_ >= options_.maxClips) {
        if (!limitLogged_) {
            coreLog()->warn("Error capture: reached the limit of {} clips; not capturing further alarms",
                            options_.maxClips);
            limitLogged_ = true;
        }
        return;
    }
    CaptureClip clip;
    clip.triggerTime = e.time;
    clipFrom_ = clipStartFor(e.time);
    clip.startsAtKeyFrame = clipFrom_ < e.time - options_.preRoll;
    clip.alarms.push_back(e);
    clip.path = options_.directory / captureFileName(e, clipCount_ + 1);
    clip_ = std::move(clip);
    lastCaptured_[key] = e.time;
    clipEnd_ = e.time + options_.postRoll;
    ++clipCount_;
    // Near the start of the input there may be less than the pre-roll to keep.
    const Time available = std::max(clipFrom_, ring_.empty() ? e.time : ring_.front().time);
    coreLog()->debug("Error capture: recording {} ({:.1f} s before{}, {} s after)", utf8(clip_->path.filename()),
                     seconds(e.time - available), clip_->startsAtKeyFrame ? " from a key frame" : "",
                     seconds(options_.postRoll));
}

void ErrorCapture::advance(Time now)
{
    if (clip_ && now >= clipEnd_) write(true);
}

void ErrorCapture::finish()
{
    if (clip_) write(false);
}

void ErrorCapture::write(bool complete)
{
    CaptureClip clip = std::move(*clip_);
    clip_.reset();
    clip.complete = complete;

    const Time from = clipFrom_;
    std::error_code ec;
    std::filesystem::create_directories(options_.directory, ec);
    std::ofstream out(clip.path, std::ios::binary | std::ios::trunc);
    if (!out) {
        clip.error = "cannot create the file";
    } else {
        for (const Entry& e : ring_) {
            if (e.time < from || e.time >= clipEnd_) continue;
            if (clip.packets == 0) clip.start = e.time;
            clip.end = e.time;
            out.write(reinterpret_cast<const char*>(e.data.data()), static_cast<std::streamsize>(e.data.size()));
            ++clip.packets;
        }
        clip.bytes = clip.packets * kTsPacketSize;
        out.close();
        if (!out) clip.error = "write failed";
    }

    if (clip.error.empty())
        coreLog()->info("Captured {:.1f} s around {} {} ({} packets{}): {}", seconds(clip.end - clip.start),
                        info(clip.alarms.front().indicator).id, info(clip.alarms.front().indicator).name, clip.packets,
                        complete ? "" : ", input ended early", utf8(clip.path));
    else
        coreLog()->error("Error capture: {}: {}", utf8(clip.path), clip.error);

    trim(clip.end); // back to keeping only the pre-roll
    if (onClip_) onClip_(clip);
}

} // namespace vid::core

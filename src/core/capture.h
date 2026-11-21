#pragma once
// Error capture: keeps the last few seconds of TS packets and, when an alarm is
// raised, writes a clip from `preRoll` before to `postRoll` after it as a .ts file.
// By default the clip starts a little earlier, at the last video key frame, so its
// video can be decoded from the first second.

#include "core/tr101290.h"
#include "core/types.h"

#include <array>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <set>
#include <optional>
#include <span>
#include <string>
#include <vector>

namespace vid::core {

using namespace std::chrono_literals;

struct CaptureOptions {
    std::filesystem::path directory;   // created if missing
    Time preRoll = 2s;
    Time postRoll = 2s;
    std::size_t maxClips = 100;        // per session; later alarms are not captured
    // Alarms of this TR 101 290 priority or more urgent start a clip. Priority 3 (SI
    // timing) is left out by default: a clip of a missing table shows nothing.
    int maxPriority = 2;
    // The same alarm (indicator and PID) isn't captured again within this much
    // stream time, so a recurring fault doesn't use up the clips. 0 = no hold-off.
    Time sameAlarmHoldOff = 60s;
    // Start at the last video key frame (random_access_indicator on a video PID)
    // before the pre-roll, if there is one within `keyFrameLookback` before it.
    bool startAtKeyFrame = true;
    Time keyFrameLookback = 8s;
    std::size_t maxBufferBytes = 64u << 20; // ring limit, for very high bitrates
};

struct CaptureClip {
    std::filesystem::path path;
    std::string error;   // set if the file couldn't be written
    Time triggerTime{0}; // stream time of the alarm that started the clip
    bool startsAtKeyFrame = false; // the pre-roll was extended back to a key frame
    Time start{0};       // stream time of the first and last packets in the clip
    Time end{0};
    std::vector<AlarmEvent> alarms; // the trigger, then any other raises during the clip
    std::uint64_t packets = 0;
    std::uint64_t bytes = 0;
    bool complete = true; // false if the input ended during the post-roll
};

class ErrorCapture {
public:
    using ClipCallback = std::function<void(const CaptureClip&)>;
    using VideoPidFilter = std::function<bool(Pid)>; // true for video PIDs

    explicit ErrorCapture(CaptureOptions options);

    void setClipCallback(ClipCallback cb) { onClip_ = std::move(cb); }
    // Tells key frames on video PIDs from random-access points on other PIDs (audio
    // is all random-access points). Without it, clips start at the plain pre-roll.
    void setVideoPidFilter(VideoPidFilter f) { isVideo_ = std::move(f); }

    // Every packet, in order (Analyzer packet callback).
    void onPacket(std::span<const std::uint8_t> packet, Pid pid, Time time);
    // Alarm transitions (Analyzer alarm callback); raises start or join a clip.
    void onAlarm(const AlarmEvent& e);
    // Lets time pass without packets (a stalled live input), so a clip still ends.
    void advance(Time now);
    // End of input: writes a clip in progress with what it has.
    void finish();

    const CaptureOptions& options() const { return options_; }
    bool recording() const { return clip_.has_value(); }
    std::size_t clipCount() const { return clipCount_; }
    // Raises not captured because the same alarm was captured within the hold-off.
    std::uint64_t heldOff() const { return heldOff_; }
    std::size_t bufferedPackets() const { return ring_.size(); }

private:
    struct Entry {
        Time time{0};
        std::array<std::uint8_t, kTsPacketSize> data{};
    };
    void trim(Time now);
    Time clipStartFor(Time trigger) const; // where a clip triggered now would start
    void write(bool complete);

    CaptureOptions options_;
    ClipCallback onClip_;
    VideoPidFilter isVideo_;
    std::deque<Entry> ring_;
    std::deque<Time> keyFrames_; // times of video key frames still in the ring
    Time clipFrom_{0};
    std::optional<CaptureClip> clip_; // in progress
    Time clipEnd_{0};
    std::size_t clipCount_ = 0;
    bool limitLogged_ = false;
    std::map<std::pair<Indicator, int>, Time> lastCaptured_; // (indicator, PID or -1) -> stream time
    std::uint64_t heldOff_ = 0;
    std::set<std::pair<Indicator, int>> heldOffLogged_;
};

// "20261121-110731-482_007_1.4-Continuity_count_error_PID0100.ts"
std::string captureFileName(const AlarmEvent& trigger, std::size_t sequence);

} // namespace vid::core

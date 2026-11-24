#pragma once
// Content checks on the decoded pictures and sound (not TR 101 290): black and frozen
// pictures, silent audio, loudness off target, captions that stopped. ContentAnalyzer
// is the judgement, fed pictures and audio; ContentMonitor decodes every video and
// audio PID of a stream with FFmpeg on its own threads and runs the analyzer on them.
// Findings are raise/clear changes for Analyzer::raiseContent/clearContent. No UI code.

#include "core/analyzer.h"
#include "video/audio_decoder.h"
#include "video/audio_meter.h"
#include "video/video_decoder.h"

#include <atomic>
#include <condition_variable>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <vector>

namespace vid::video {

struct ContentOptions {
    // C.1: at least blackRatio of the picture at or below blackLevel (a share of the
    // luma range above black), for blackSeconds.
    double blackSeconds = 2.0;
    double blackLevel = 0.10;
    double blackRatio = 0.98;
    // C.2: no region of the picture (a 16 x 9 grid) changes by more than freezeDifference
    // luma levels (8-bit, mean absolute difference) from the picture that started it,
    // for freezeSeconds. Black pictures are C.1 only.
    double freezeSeconds = 5.0;
    double freezeDifference = 2.0;
    // C.3: every channel below -60 dBFS (RMS of 100 ms blocks) for silenceSeconds.
    double silenceSeconds = 5.0;
    // C.4: gated loudness (BS.1770) over the last loudnessWindow seconds more than
    // loudnessTolerance LU from loudnessTarget (EBU R128 -23 LUFS; ATSC A/85 -24 LKFS).
    double loudnessTarget = -23.0;
    double loudnessTolerance = 5.0;
    double loudnessWindow = 30.0;
    // C.5: a video PID that carried closed captions (CEA-608/708) without any for this long.
    double captionLossSeconds = 10.0;
};

struct ContentFinding {
    core::Indicator indicator{};
    core::Pid pid = 0;
    bool raised = false; // else cleared
    std::string detail;
};

struct VideoContent {
    core::Pid pid = 0;
    DecoderStats decoder;
    std::uint64_t pictures = 0; // analysed
    double luma = 0.0;          // mean luma of the last picture, 8-bit
    bool black = false;         // the last picture was black
    double blackFor = 0.0;      // seconds black so far (0 if not)
    double stillFor = 0.0;      // seconds without a change (0 if changing)
    std::uint8_t captions = 0;  // kinds seen so far (kCaptions608 | kCaptions708)
    std::optional<double> captionsAgo; // seconds since the last picture with captions
};

struct AudioContent {
    core::Pid pid = 0;
    core::AudioCoding coding = core::AudioCoding::None;
    AudioStats decoder;
    AudioMeter::Reading levels;
};

struct ContentStatus {
    ContentOptions options;
    std::vector<VideoContent> video;
    std::vector<AudioContent> audio;
};

// Judges pictures and audio of one PID at a time. Durations are measured in media
// time (PTS), so they hold whether the input is real time or faster. Not thread-safe.
class ContentAnalyzer {
public:
    explicit ContentAnalyzer(ContentOptions options = {});
    const ContentOptions& options() const { return options_; }

    void picture(core::Pid pid, const Picture& p);
    void audio(core::Pid pid, const AudioChunk& c);
    // The PID is gone (not in the PMTs any more): its alarms clear.
    void remove(core::Pid pid);

    void takeFindings(std::vector<ContentFinding>& out);
    std::optional<VideoContent> video(core::Pid pid) const; // decoder stats left empty
    std::optional<AudioMeter::Reading> levels(core::Pid pid) const;

private:
    struct Video {
        std::optional<std::int64_t> lastPts;
        double t = 0.0; // media seconds since the first picture
        std::uint64_t pictures = 0;
        double luma = 0.0;
        bool black = false;
        std::optional<double> blackSince;
        bool blackAlarm = false;
        int refWidth = 0, refHeight = 0;
        std::vector<std::uint8_t> reference; // subsampled luma of the picture a still period started with
        double stillSince = 0.0;
        bool hasReference = false;
        bool frozenAlarm = false;
        std::uint8_t captions = 0;
        double lastCaption = 0.0;
        bool captionAlarm = false;
    };
    struct Audio {
        explicit Audio(double window) : meter(window) {}
        AudioMeter meter;
        bool silenceAlarm = false;
        bool loudnessAlarm = false;
    };
    void emit(core::Indicator i, core::Pid pid, bool raised, std::string detail = {});

    ContentOptions options_;
    std::map<core::Pid, Video> video_;
    std::map<core::Pid, std::unique_ptr<Audio>> audio_;
    std::vector<ContentFinding> findings_;
    std::vector<std::uint8_t> sample_; // scratch
};

// What the monitor decodes: video PIDs (stream_type) and audio PIDs (coding).
struct ContentStreams {
    std::map<core::Pid, std::uint8_t> video;          // codecForStreamType() != None
    std::map<core::Pid, core::AudioCoding> audio;     // AudioDecoder::canDecode()
    bool operator==(const ContentStreams&) const = default;
};
// The decodable streams of the programs' PMTs.
ContentStreams contentStreams(const std::map<std::uint16_t, core::ProgramInfo>& programs);

class ContentMonitor {
public:
    explicit ContentMonitor(ContentOptions options = {});
    ~ContentMonitor();
    ContentMonitor(const ContentMonitor&) = delete;
    ContentMonitor& operator=(const ContentMonitor&) = delete;

    // The streams to decode: decoders start and stop to match (PIDs that stay keep theirs).
    void setStreams(const ContentStreams& streams);
    // A TS packet from the input; quick and lock-free (any thread, one at a time).
    void pushPacket(std::span<const std::uint8_t> packet, core::Pid pid);
    // The input ended: decoders drain what they hold.
    void endOfStream();

    // Raise/clear changes since the last call.
    void takeFindings(std::vector<ContentFinding>& out);
    ContentStatus status() const;
    // A copy of the newest picture analysed on `pid` (nullopt: the first video PID) if
    // it is newer than `number` (Picture::number); false otherwise. `shown`: its PID.
    bool latestPicture(std::optional<core::Pid> pid, Picture& out, std::uint64_t number, core::Pid* shown = nullptr) const;

private:
    struct VideoEntry {
        core::Pid pid;
        std::uint8_t streamType;
        VideoDecoder decoder;
        Picture work;
        mutable std::mutex latestMutex;
        Picture latest;
    };
    struct AudioEntry {
        core::Pid pid;
        core::AudioCoding coding;
        AudioDecoder decoder;
    };
    struct Table {
        std::vector<std::shared_ptr<VideoEntry>> video;
        std::vector<std::shared_ptr<AudioEntry>> audio;
    };
    void loop();
    void analyse(); // monitor thread

    ContentOptions options_;
    std::atomic<std::shared_ptr<const Table>> table_;
    ContentStreams streams_; // setStreams() callers

    mutable std::mutex mutex_; // analyzer_, findings, removed
    ContentAnalyzer analyzer_;
    std::vector<core::Pid> removed_; // PIDs whose alarms are to clear
    std::condition_variable cv_;
    bool stop_ = false;
    std::thread thread_;
};

} // namespace vid::video

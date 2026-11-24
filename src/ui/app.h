#pragma once

#include "app/session.h"
#include "video/audio_decoder.h"
#include "video/video_decoder.h"

#include <chrono>
#include <cstdint>
#include <deque>
#include <map>
#include <utility>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

struct SDL_Window;
struct SDL_Renderer;
struct SDL_Texture;
struct SDL_AudioStream;

namespace vid::ui {

// Owns the SDL window/renderer and the Dear ImGui context, runs the main loop,
// and draws the panels from snapshots of the analysis session.
class App {
public:
    App() = default;
    ~App();
    App(const App&) = delete;
    App& operator=(const App&) = delete;

    bool init();
    int run();

    // Fills the path field and starts analyzing (UTF-8 path).
    void openFile(const std::string& path);
    // Fills the network fields from a udp://, rtp:// or srt:// URL and starts receiving.
    bool openUrl(const std::string& url);
    // A file path or a udp:// / rtp:// / srt:// URL (command line, drag and drop).
    void openSource(const std::string& source);
    // Real-time pacing for files (the Input panel's checkbox).
    void setRealtime(bool on) { realtime_ = on; }

private:
    // app.cpp
    void drawFrame();
    void drawMenuBar();
    void buildDefaultLayout(unsigned dockspaceId);
    void dockNewWindows();
    void showOpenDialog();
    void pollSession();
    void startAnalysis();
    void runAgain(); // the last successful start, as it was (F5)
    core::AnalyzerOptions analyzerOptions() const; // for the next analysis
    bool isInCaptureDir(const std::string& fileUtf8) const;
    bool fieldsMatchLastRun() const;
    void setUdpFields(const core::UdpEndpoint& ep);
    void setSrtFields(const core::SrtEndpoint& ep);
    void resetHistories();
    core::UdpEndpoint udpEndpointFromFields() const;
    core::SrtEndpoint srtEndpointFromFields() const;
    void refreshInterfaces();
    void updateVideo();                               // decoder PID selection, texture upload
    void updateAudio();                               // audio PID selection, feeding the audio device
    bool openAudioOut(int sampleRate, int channels);  // (re)opens the device stream for this format
    void resetAudioOut();                             // drops what is queued, pauses until refilled
    double audioQueuedSeconds() const;
    std::optional<std::int64_t> audioClock() const;   // the PTS being heard (90 kHz), while playing
    void playClip(const std::filesystem::path& path); // analyze a captured clip in real time
    int interfaceIndex(const std::string& address); // 0 if empty; adds unknown addresses

    // panels.cpp
    void drawInputPanel();
    void drawFileInput(bool running);
    void drawUdpInput(bool running);
    void drawSrtInput(bool running);
    bool drawInterfaceCombo(const char* id, int& index, const char* defaultLabel);
    void drawNetworkStats();
    void drawSrtStats();
    void drawOverviewPanel();
    void drawTr101290Panel();
    void drawPidPanel();
    void drawBitratePanel();
    void drawAlarmsPanel();
    void drawLogPanel();
    void drawVideoPanel();
    void drawCapturesPanel();
    double averageBitrate(std::uint64_t packets) const; // over the whole analysis so far

    SDL_Window* window_ = nullptr;
    SDL_Renderer* renderer_ = nullptr;
    bool imguiReady_ = false;
    bool running_ = true;
    bool layoutChecked_ = false;
    bool resetLayout_ = false;
    // Bump when the default layout changes (panels added or moved), so saved
    // layouts from before are rebuilt once. 1 = before versioning.
    static constexpr int kLayoutVersion = 2;
    int savedLayoutVersion_ = 1; // from the ini's [Vidalizer][Layout] section
    bool showImGuiDemo_ = false;
    bool showImPlotDemo_ = false;

    // Video (declared before session_ so it outlives the session's packet tap)
    video::VideoDecoder video_;
    struct VideoChoice {
        core::Pid pid;
        std::uint8_t streamType;
        bool operator==(const VideoChoice&) const = default;
    };
    std::optional<core::Pid> videoPid_;       // user's choice; nullopt = first video stream
    // videoPid_ for the packet tap (analysis thread): -1 = Auto (first video stream).
    std::atomic<int> videoWanted_{-1};
    std::optional<VideoChoice> videoActive_;  // what the decoder was started on

    // Audio (also declared before session_). It plays only for real-time inputs (a
    // paced file, or a live one), and is then the clock the pictures are shown by.
    video::AudioDecoder audio_;
    struct AudioChoice {
        core::Pid pid;
        core::AudioCoding coding;
    };
    std::optional<core::Pid> audioPid_; // user's choice; nullopt = Auto (the video's program)
    bool audioOff_ = false;
    bool audioMuted_ = false;
    float audioVolume_ = 1.0f;
    bool audioAllowed_ = false;               // this analysis is real time
    std::optional<AudioChoice> audioActive_;  // what is being decoded (or chosen but unsupported)
    SDL_AudioStream* audioStream_ = nullptr;  // default playback device, F32 input
    int audioRate_ = 0, audioChannels_ = 0;   // its input format
    std::optional<std::int64_t> audioEndPts_; // PTS just after the last sample queued
    bool audioPlaying_ = false;               // device running (after the prebuffer)
    std::string audioError_;                  // the audio device couldn't be opened
    std::vector<video::AudioChunk> audioChunks_;
    double audioQueueAverage_ = 0.0;               // seconds queued, smoothed
    static constexpr double kAudioPrebuffer = 0.2; // seconds queued before playing starts
    static constexpr double kAudioTarget = 0.3;    // seconds queued the playback rate aims for
    static constexpr double kAudioMaxQueue = 1.5;  // more is dropped
    video::Picture picture_;
    bool havePicture_ = false;
    SDL_Texture* videoTexture_ = nullptr;
    int videoTexWidth_ = 0, videoTexHeight_ = 0;
    int videoTexColorspace_ = 0;
    bool videoDrained_ = false; // endOfStream() sent for the finished file

    // TR 101 290 Priority 3 (DVB SI) for the next analysis
    core::Priority3Mode priority3_ = core::Priority3Mode::Auto;
    // Content checks (C.1-C.5) for the next analysis (real-time inputs only)
    bool contentChecks_ = true;

    // Error capture
    bool captureEnabled_ = true;
    char captureDir_[1024] = {};
    bool suppressCaptureOnce_ = false; // playing a clip: don't capture clips of clips
    std::string captureOffReason_;     // why the current analysis isn't capturing
    std::vector<core::CaptureClip> clips_;
    std::chrono::steady_clock::time_point lastClipCheck_{}; // when the files were last checked

    // Analysis
    app::Session session_;
    app::Snapshot snap_;
    std::chrono::steady_clock::time_point lastSnapshot_{};
    enum class SourceType { File, Udp, Srt };
    SourceType sourceType_ = SourceType::File;
    std::string inputError_;
    struct LastRun {
        SourceType type = SourceType::File;
        std::string path; // file (UTF-8)
        bool realtime = false;
        core::UdpEndpoint udp;
        core::SrtEndpoint srt;
        bool capture = true;      // capture allowed: false for a clip being played
        std::string capturedInto; // captures folder its clips went to ("" if none)
    };
    std::optional<LastRun> lastRun_;

    // File source
    char pathBuf_[1024] = {};
    bool realtime_ = false;

    // UDP/RTP source
    char udpAddress_[64] = "239.1.1.1"; // group, or local unicast address; empty = any
    int udpPort_ = 1234;
    char udpSource_[64] = {};           // SSM sender; empty = any source
    int udpInterface_ = 0;              // 0 = system default, else interfaces_[i - 1]
    int udpEncap_ = 0;                  // core::Encapsulation
    std::vector<core::NetworkInterface> interfaces_;

    // SRT source
    int srtMode_ = 0;                   // core::SrtMode
    char srtHost_[256] = {};            // caller: remote host; listener: local IP, empty = any
    int srtPort_ = 9000;
    int srtAdapter_ = 0;                // 0 = default, else interfaces_[i - 1]
    char srtStreamId_[513] = {};
    char srtPassphrase_[80] = {};
    bool srtShowPassphrase_ = false;
    int srtKeyLength_ = 0;              // index into {default, 16, 24, 32}
    int srtLatency_ = 120;              // ms

    // File dialog result (the SDL callback may run on another thread)
    std::mutex dialogMutex_;
    std::optional<std::string> dialogPath_;

    // Alarm history (drained from the session)
    std::vector<core::AlarmEvent> alarmHistory_;
    bool alarmsAutoScroll_ = true;
    std::deque<core::CueEvent> cues_; // SCTE 35, without splice_null heartbeats
    // Every error occurrence (drained from the session), as runs: errors of one
    // indicator + PID join one row until that alarm clears, so a steady fault (a
    // PCR every 70 ms: 14 errors/s) is one row, not thousands that push the rest out.
    struct ErrorRow {
        core::Time first{0}, last{0};
        core::Indicator indicator{};
        std::optional<core::Pid> pid;
        std::string detail; // the latest error's
        std::uint64_t count = 0;
        std::optional<core::Time> closedAt; // the alarm cleared: later errors start a new row
    };
    static constexpr std::size_t kMaxErrorRows = 50000; // oldest rows dropped
    std::deque<ErrorRow> errorRows_;
    std::uint64_t errorRowBase_ = 0;                          // serial number of errorRows_.front()
    std::map<std::pair<int, int>, std::uint64_t> openRuns_;   // (indicator, PID or -1) -> row serial
    std::uint64_t errorTotal_ = 0;                            // errors in errorRows_ (sum of counts)
    void addError(const core::ErrorEvent& e);
    void endErrorRun(const core::AlarmEvent& a); // a Cleared alarm closes its row
    void clearErrorRows();
    bool errorsAutoScroll_ = true;
    int errorFilter_ = -1; // index of an Indicator, or -1 for all

    // Bitrate history: one entry per sample, per-PID series aligned with times
    std::vector<double> sampleTimes_;
    std::vector<double> sampleTotal_;
    std::map<core::Pid, std::vector<double>> samplePids_;
    bool plotPerPid_ = false;

    // Log panel
    int logMinLevel_ = 2; // spdlog::level::info
    bool logAutoScroll_ = true;
};

} // namespace vid::ui

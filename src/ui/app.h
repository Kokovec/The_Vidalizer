#pragma once

#include "app/session.h"
#include "video/video_decoder.h"

#include <chrono>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

struct SDL_Window;
struct SDL_Renderer;
struct SDL_Texture;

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
    video::Picture picture_;
    bool havePicture_ = false;
    SDL_Texture* videoTexture_ = nullptr;
    int videoTexWidth_ = 0, videoTexHeight_ = 0;
    int videoTexColorspace_ = 0;
    bool videoDrained_ = false; // endOfStream() sent for the finished file

    // TR 101 290 Priority 3 (DVB SI) for the next analysis
    bool priority3_ = true;

    // Error capture
    bool captureEnabled_ = true;
    char captureDir_[1024] = {};
    bool suppressCaptureOnce_ = false; // playing a clip: don't capture clips of clips
    bool rerunNoCapture_ = false;      // Run again of a file already captured into this folder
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
    // Every error occurrence (drained from the session), newest last
    static constexpr std::size_t kMaxErrorHistory = 50000;
    std::vector<core::ErrorEvent> errorHistory_;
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

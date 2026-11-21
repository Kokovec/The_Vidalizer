#pragma once

#include "app/session.h"

#include <chrono>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

struct SDL_Window;
struct SDL_Renderer;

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

private:
    // app.cpp
    void drawFrame();
    void drawMenuBar();
    void buildDefaultLayout(unsigned dockspaceId);
    void showOpenDialog();
    void pollSession();
    void startAnalysis();

    // panels.cpp
    void drawInputPanel();
    void drawOverviewPanel();
    void drawTr101290Panel();
    void drawPidPanel();
    void drawBitratePanel();
    void drawAlarmsPanel();
    void drawLogPanel();

    SDL_Window* window_ = nullptr;
    SDL_Renderer* renderer_ = nullptr;
    bool imguiReady_ = false;
    bool running_ = true;
    bool layoutChecked_ = false;
    bool resetLayout_ = false;
    bool showImGuiDemo_ = false;
    bool showImPlotDemo_ = false;

    // Analysis
    app::Session session_;
    app::Snapshot snap_;
    std::chrono::steady_clock::time_point lastSnapshot_{};
    char pathBuf_[1024] = {};
    bool realtime_ = false;
    std::string inputError_;

    // File dialog result (the SDL callback may run on another thread)
    std::mutex dialogMutex_;
    std::optional<std::string> dialogPath_;

    // Alarm history (drained from the session)
    std::vector<core::AlarmEvent> alarmHistory_;
    bool alarmsAutoScroll_ = true;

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

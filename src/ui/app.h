#pragma once

struct SDL_Window;
struct SDL_Renderer;

namespace vid::ui {

// Owns the SDL window/renderer and the Dear ImGui context, and runs the main loop.
class App {
public:
    App() = default;
    ~App();
    App(const App&) = delete;
    App& operator=(const App&) = delete;

    bool init();
    int run();

private:
    void drawFrame();
    void drawMenuBar();
    void drawInputPanel();
    void drawOverviewPanel();
    void drawTr101290Panel();
    void drawPidPanel();
    void drawBitratePanel();
    void drawLogPanel();

    SDL_Window* window_ = nullptr;
    SDL_Renderer* renderer_ = nullptr;
    bool imguiReady_ = false;
    bool running_ = true;
    bool showImGuiDemo_ = false;
    bool showImPlotDemo_ = false;
    int logMinLevel_ = 2; // spdlog::level::info
    bool logAutoScroll_ = true;
};

} // namespace vid::ui

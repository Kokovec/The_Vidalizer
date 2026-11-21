#include "ui/app.h"

#include "app/logging.h"

#include <SDL3/SDL.h>
#include <imgui.h>
#include <imgui_impl_sdl3.h>
#include <imgui_impl_sdlrenderer3.h>
#include <implot.h>

#include <algorithm>
#include <memory>
#include <string>

namespace vid::ui {

namespace {
constexpr const char* kWindowTitle = "The Vidalizer";
constexpr int kInitialWidth = 1600;
constexpr int kInitialHeight = 900;

std::shared_ptr<spdlog::logger> uiLog()
{
    if (auto l = spdlog::get("ui")) return l;
    if (auto d = spdlog::default_logger()) return d;
    static const auto silent = std::make_shared<spdlog::logger>("ui");
    return silent;
}

void openLogFolder()
{
    std::string url = "file:///" + vid::logging::defaultLogDir().generic_string();
    if (!SDL_OpenURL(url.c_str())) uiLog()->warn("Could not open {}: {}", url, SDL_GetError());
}

ImVec4 levelColor(spdlog::level::level_enum level)
{
    switch (level) {
    case spdlog::level::trace: return {0.55f, 0.55f, 0.55f, 1.0f};
    case spdlog::level::debug: return {0.60f, 0.75f, 0.90f, 1.0f};
    case spdlog::level::warn: return {1.00f, 0.80f, 0.30f, 1.0f};
    case spdlog::level::err:
    case spdlog::level::critical: return {1.00f, 0.40f, 0.40f, 1.0f};
    default: return ImGui::GetStyleColorVec4(ImGuiCol_Text);
    }
}
} // namespace

App::~App()
{
    if (imguiReady_) {
        ImGui_ImplSDLRenderer3_Shutdown();
        ImGui_ImplSDL3_Shutdown();
        ImPlot::DestroyContext();
        ImGui::DestroyContext();
    }
    if (renderer_) SDL_DestroyRenderer(renderer_);
    if (window_) SDL_DestroyWindow(window_);
    SDL_Quit();
}

bool App::init()
{
    const int sdlVersion = SDL_GetVersion();
    uiLog()->debug("SDL {}.{}.{}, Dear ImGui {}, ImPlot {}", SDL_VERSIONNUM_MAJOR(sdlVersion),
                   SDL_VERSIONNUM_MINOR(sdlVersion), SDL_VERSIONNUM_MICRO(sdlVersion), IMGUI_VERSION, IMPLOT_VERSION);
    if (!SDL_Init(SDL_INIT_VIDEO)) {
        uiLog()->critical("SDL_Init failed: {}", SDL_GetError());
        return false;
    }

    const float scale = SDL_GetDisplayContentScale(SDL_GetPrimaryDisplay());
    const SDL_WindowFlags flags =
        SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIDDEN | SDL_WINDOW_HIGH_PIXEL_DENSITY;
    window_ = SDL_CreateWindow(kWindowTitle, static_cast<int>(kInitialWidth * scale),
                               static_cast<int>(kInitialHeight * scale), flags);
    if (!window_) {
        uiLog()->critical("SDL_CreateWindow failed: {}", SDL_GetError());
        return false;
    }

    renderer_ = SDL_CreateRenderer(window_, nullptr);
    if (!renderer_) {
        uiLog()->critical("SDL_CreateRenderer failed: {}", SDL_GetError());
        return false;
    }
    uiLog()->info("Renderer: {}, display scale {:.2f}", SDL_GetRendererName(renderer_), scale);
    SDL_SetRenderVSync(renderer_, 1);
    SDL_SetWindowPosition(window_, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
    SDL_ShowWindow(window_);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImPlot::CreateContext();

    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    io.ConfigFlags |= ImGuiConfigFlags_DockingEnable;
    io.IniFilename = "vidalizer_layout.ini";

    ImGui::StyleColorsDark();
    ImGuiStyle& style = ImGui::GetStyle();
    style.ScaleAllSizes(scale);
    style.FontScaleDpi = scale;

    ImGui_ImplSDL3_InitForSDLRenderer(window_, renderer_);
    ImGui_ImplSDLRenderer3_Init(renderer_);
    imguiReady_ = true;
    return true;
}

int App::run()
{
    while (running_) {
        SDL_Event event;
        while (SDL_PollEvent(&event)) {
            ImGui_ImplSDL3_ProcessEvent(&event);
            if (event.type == SDL_EVENT_QUIT) running_ = false;
            if (event.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED &&
                event.window.windowID == SDL_GetWindowID(window_))
                running_ = false;
        }

        // Don't spin while minimized.
        if (SDL_GetWindowFlags(window_) & SDL_WINDOW_MINIMIZED) {
            SDL_Delay(10);
            continue;
        }

        ImGui_ImplSDLRenderer3_NewFrame();
        ImGui_ImplSDL3_NewFrame();
        ImGui::NewFrame();

        drawFrame();

        ImGui::Render();
        const ImGuiIO& io = ImGui::GetIO();
        SDL_SetRenderScale(renderer_, io.DisplayFramebufferScale.x, io.DisplayFramebufferScale.y);
        SDL_SetRenderDrawColorFloat(renderer_, 0.08f, 0.08f, 0.10f, 1.0f);
        SDL_RenderClear(renderer_);
        ImGui_ImplSDLRenderer3_RenderDrawData(ImGui::GetDrawData(), renderer_);
        SDL_RenderPresent(renderer_);
    }
    return 0;
}

void App::drawFrame()
{
    drawMenuBar();
    ImGui::DockSpaceOverViewport();

    drawInputPanel();
    drawOverviewPanel();
    drawTr101290Panel();
    drawPidPanel();
    drawBitratePanel();
    drawLogPanel();

    if (showImGuiDemo_) ImGui::ShowDemoWindow(&showImGuiDemo_);
    if (showImPlotDemo_) ImPlot::ShowDemoWindow(&showImPlotDemo_);
}

void App::drawMenuBar()
{
    if (!ImGui::BeginMainMenuBar()) return;
    if (ImGui::BeginMenu("File")) {
        if (ImGui::MenuItem("Open log folder")) openLogFolder();
        ImGui::Separator();
        if (ImGui::MenuItem("Exit", "Alt+F4")) running_ = false;
        ImGui::EndMenu();
    }
    if (ImGui::BeginMenu("Help")) {
        ImGui::MenuItem("ImGui demo", nullptr, &showImGuiDemo_);
        ImGui::MenuItem("ImPlot demo", nullptr, &showImPlotDemo_);
        ImGui::EndMenu();
    }
    ImGui::EndMainMenuBar();
}

// --- Placeholder panels. These will be wired to the analysis engine. ---

void App::drawInputPanel()
{
    ImGui::Begin("Input");
    ImGui::TextDisabled("No input selected.");
    ImGui::End();
}

void App::drawOverviewPanel()
{
    ImGui::Begin("Overview");
    ImGui::TextDisabled("Stream summary: programs, total bitrate, packet counts.");
    ImGui::End();
}

void App::drawTr101290Panel()
{
    ImGui::Begin("TR 101 290");
    ImGui::TextDisabled("Priority 1 / 2 / 3 checks.");
    ImGui::End();
}

void App::drawPidPanel()
{
    ImGui::Begin("PIDs");
    ImGui::TextDisabled("Per-PID table: type, bitrate, CC errors.");
    ImGui::End();
}

void App::drawBitratePanel()
{
    ImGui::Begin("Bitrate");
    ImGui::TextDisabled("Bitrate over time.");
    ImGui::End();
}

// Application diagnostics from the in-memory log buffer.
void App::drawLogPanel()
{
    if (!ImGui::Begin("Log")) {
        ImGui::End();
        return;
    }

    static const char* kLevels[] = {"trace", "debug", "info", "warn", "error", "critical"};
    ImGui::SetNextItemWidth(ImGui::GetFontSize() * 7);
    ImGui::Combo("Level", &logMinLevel_, kLevels, IM_ARRAYSIZE(kLevels));
    ImGui::SameLine();
    ImGui::Checkbox("Auto-scroll", &logAutoScroll_);
    ImGui::SameLine();
    if (ImGui::Button("Open folder")) openLogFolder();
    if (auto file = vid::logging::currentLogFile()) {
        ImGui::SameLine();
        ImGui::TextDisabled("%s", file->string().c_str());
    }
    ImGui::Separator();

    const auto all = vid::logging::recentLines();
    std::vector<const vid::logging::LogLine*> lines;
    lines.reserve(all.size());
    for (const auto& l : all)
        if (static_cast<int>(l.level) >= logMinLevel_) lines.push_back(&l);

    ImGui::BeginChild("lines", ImVec2(0, 0), ImGuiChildFlags_None, ImGuiWindowFlags_HorizontalScrollbar);
    ImGuiListClipper clipper;
    clipper.Begin(static_cast<int>(lines.size()));
    while (clipper.Step()) {
        for (int i = clipper.DisplayStart; i < clipper.DisplayEnd; ++i) {
            const auto& l = *lines[static_cast<std::size_t>(i)];
            const auto lvl = spdlog::level::to_string_view(l.level);
            ImGui::TextColored(levelColor(l.level), "%s %-5.*s [%s] %s", l.time.c_str(), static_cast<int>(lvl.size()),
                               lvl.data(), l.logger.c_str(), l.text.c_str());
        }
    }
    if (logAutoScroll_ && ImGui::GetScrollY() >= ImGui::GetScrollMaxY()) ImGui::SetScrollHereY(1.0f);
    ImGui::EndChild();
    ImGui::End();
}

} // namespace vid::ui

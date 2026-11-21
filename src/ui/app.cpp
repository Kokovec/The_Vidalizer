#include "ui/app.h"

#include <SDL3/SDL.h>
#include <imgui.h>
#include <imgui_impl_sdl3.h>
#include <imgui_impl_sdlrenderer3.h>
#include <implot.h>

#include <cstdio>

namespace vid::ui {

namespace {
constexpr const char* kWindowTitle = "The Vidalizer";
constexpr int kInitialWidth = 1600;
constexpr int kInitialHeight = 900;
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
    if (!SDL_Init(SDL_INIT_VIDEO)) {
        std::fprintf(stderr, "SDL_Init failed: %s\n", SDL_GetError());
        return false;
    }

    const float scale = SDL_GetDisplayContentScale(SDL_GetPrimaryDisplay());
    const SDL_WindowFlags flags =
        SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIDDEN | SDL_WINDOW_HIGH_PIXEL_DENSITY;
    window_ = SDL_CreateWindow(kWindowTitle, static_cast<int>(kInitialWidth * scale),
                               static_cast<int>(kInitialHeight * scale), flags);
    if (!window_) {
        std::fprintf(stderr, "SDL_CreateWindow failed: %s\n", SDL_GetError());
        return false;
    }

    renderer_ = SDL_CreateRenderer(window_, nullptr);
    if (!renderer_) {
        std::fprintf(stderr, "SDL_CreateRenderer failed: %s\n", SDL_GetError());
        return false;
    }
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

    if (showImGuiDemo_) ImGui::ShowDemoWindow(&showImGuiDemo_);
    if (showImPlotDemo_) ImPlot::ShowDemoWindow(&showImPlotDemo_);
}

void App::drawMenuBar()
{
    if (!ImGui::BeginMainMenuBar()) return;
    if (ImGui::BeginMenu("File")) {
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

} // namespace vid::ui

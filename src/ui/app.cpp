#include "ui/app.h"

#include "app/logging.h"
#include "ui/ui_util.h"

#include <SDL3/SDL.h>
#include <imgui.h>
#include <imgui_impl_sdl3.h>
#include <imgui_impl_sdlrenderer3.h>
#include <imgui_internal.h> // DockBuilder API
#include <implot.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <cwctype>

namespace vid::ui {

namespace {
constexpr const char* kWindowTitle = "The Vidalizer";
constexpr int kInitialWidth = 1600;
constexpr int kInitialHeight = 900;
constexpr auto kSnapshotInterval = std::chrono::milliseconds(100); // panels refresh at 10 Hz
constexpr std::size_t kMaxAlarmHistory = 20000;
constexpr std::size_t kMaxSamples = 36000; // 10 h at one sample per second

void openLogFolder() { openFolder(vid::logging::defaultLogDir()); }
} // namespace

void openFolder(const std::filesystem::path& dir)
{
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    const auto u8 = dir.generic_u8string();
    const std::string url = "file:///" + std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
    if (!SDL_OpenURL(url.c_str())) uiLog()->warn("Could not open {}: {}", url, SDL_GetError());
}

App::~App()
{
    session_.setPacketTap({});
    session_.stop();
    if (audioStream_) SDL_DestroyAudioStream(audioStream_);
    if (videoTexture_) SDL_DestroyTexture(videoTexture_);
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

    const SDL_DisplayID display = SDL_GetPrimaryDisplay();
    const float scale = SDL_GetDisplayContentScale(display);
    int width = static_cast<int>(kInitialWidth * scale);
    int height = static_cast<int>(kInitialHeight * scale);
    if (SDL_Rect usable; SDL_GetDisplayUsableBounds(display, &usable)) { // keep the window on screen
        width = std::min(width, usable.w * 9 / 10);
        height = std::min(height, usable.h * 9 / 10);
    }
    const SDL_WindowFlags flags =
        SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIDDEN | SDL_WINDOW_HIGH_PIXEL_DENSITY;
    window_ = SDL_CreateWindow(kWindowTitle, width, height, flags);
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
    // Our own ini section, "[Vidalizer][Layout] Version=N", so a layout saved before
    // panels were added or moved is rebuilt once. Registered before the ini loads
    // (on the first frame).
    ImGuiSettingsHandler layoutHandler;
    layoutHandler.TypeName = "Vidalizer";
    layoutHandler.TypeHash = ImHashStr("Vidalizer");
    layoutHandler.UserData = this;
    layoutHandler.ReadOpenFn = [](ImGuiContext*, ImGuiSettingsHandler*, const char* name) -> void* {
        return std::strcmp(name, "Layout") == 0 ? reinterpret_cast<void*>(1) : nullptr;
    };
    layoutHandler.ReadLineFn = [](ImGuiContext*, ImGuiSettingsHandler* h, void*, const char* line) {
        int version = 0;
        if (std::sscanf(line, "Version=%d", &version) == 1) static_cast<App*>(h->UserData)->savedLayoutVersion_ = version;
    };
    layoutHandler.WriteAllFn = [](ImGuiContext*, ImGuiSettingsHandler* h, ImGuiTextBuffer* out) {
        out->appendf("[%s][Layout]\nVersion=%d\n\n", h->TypeName, static_cast<App*>(h->UserData)->savedLayoutVersion_);
    };
    ImGui::AddSettingsHandler(&layoutHandler);

    ImGui::StyleColorsDark();
    ImGuiStyle& style = ImGui::GetStyle();
    style.ScaleAllSizes(scale);
    style.FontScaleDpi = scale;

    ImGui_ImplSDL3_InitForSDLRenderer(window_, renderer_);
    ImGui_ImplSDLRenderer3_Init(renderer_);
    imguiReady_ = true;

    refreshInterfaces();
    std::snprintf(captureDir_, sizeof(captureDir_), "%s",
                  utf8(vid::logging::defaultLogDir().parent_path() / "captures").c_str());
    // Video packets go straight from the analysis thread to the decoder thread.
    // In Auto, the first video PID of the PMTs starts the decoder right here, so a
    // file read in milliseconds still gets its video decoded.
    session_.setPacketTap([this](std::span<const std::uint8_t> packet, core::Pid pid, std::uint8_t streamType,
                                 core::Time) {
        if (!video_.pid() && video::codecForStreamType(streamType) != video::Codec::None) {
            const int wanted = videoWanted_.load(std::memory_order_relaxed);
            if (wanted < 0 || wanted == pid) video_.start(pid, streamType);
        }
        video_.pushPacket(packet, pid);
        audio_.pushPacket(packet, pid);
    });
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
            if (event.type == SDL_EVENT_DROP_FILE && event.drop.data) openFile(event.drop.data);
            if (event.type == SDL_EVENT_DROP_TEXT && event.drop.data) openSource(event.drop.data); // e.g. a dragged URL
        }

        {
            std::optional<std::string> chosen;
            {
                std::lock_guard lock(dialogMutex_);
                chosen.swap(dialogPath_);
            }
            if (chosen) openFile(*chosen);
        }
        pollSession(); // also while minimized: alarm and clip histories keep up, the video keeps decoding

        // Don't draw while minimized.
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

// ---------------------------------------------------------------------------
// Analysis session plumbing
// ---------------------------------------------------------------------------

void App::openFile(const std::string& path)
{
    sourceType_ = SourceType::File;
    std::snprintf(pathBuf_, sizeof(pathBuf_), "%s", path.c_str());
    startAnalysis();
}

bool App::openUrl(const std::string& url)
{
    std::string error;
    if (core::looksLikeSrtUrl(url)) {
        sourceType_ = SourceType::Srt;
        const auto ep = core::parseSrtUrl(url, &error);
        if (!ep) {
            inputError_ = "srt:// URL: " + error; // not the URL itself: it may hold a passphrase
            uiLog()->error("{}", inputError_);
            return false;
        }
        setSrtFields(*ep);
        startAnalysis();
        return true;
    }

    sourceType_ = SourceType::Udp;
    const auto ep = core::parseUdpUrl(url, &error);
    if (!ep) {
        inputError_ = url + ": " + error;
        uiLog()->error("{}", inputError_);
        return false;
    }
    setUdpFields(*ep);
    startAnalysis();
    return true;
}

void App::setSrtFields(const core::SrtEndpoint& ep)
{
    srtMode_ = static_cast<int>(ep.mode);
    std::snprintf(srtHost_, sizeof(srtHost_), "%s", ep.host.c_str());
    srtPort_ = ep.port;
    std::snprintf(srtStreamId_, sizeof(srtStreamId_), "%s", ep.streamId.c_str());
    std::snprintf(srtPassphrase_, sizeof(srtPassphrase_), "%s", ep.passphrase.c_str());
    srtKeyLength_ = ep.keyLength == 16 ? 1 : ep.keyLength == 24 ? 2 : ep.keyLength == 32 ? 3 : 0;
    srtLatency_ = ep.latencyMs;
    srtAdapter_ = interfaceIndex(ep.adapter);
}

void App::setUdpFields(const core::UdpEndpoint& ep)
{
    std::snprintf(udpAddress_, sizeof(udpAddress_), "%s", ep.address.c_str());
    std::snprintf(udpSource_, sizeof(udpSource_), "%s", ep.source.c_str());
    udpPort_ = ep.port;
    udpEncap_ = static_cast<int>(ep.encapsulation);
    udpInterface_ = interfaceIndex(ep.interfaceAddress);
}

// Starts the last analysis again, exactly as it was (even if the fields changed).
void App::runAgain()
{
    if (!lastRun_) return;
    const LastRun run = *lastRun_;
    sourceType_ = run.type;
    switch (run.type) {
    case SourceType::File:
        std::snprintf(pathBuf_, sizeof(pathBuf_), "%s", run.path.c_str());
        realtime_ = run.realtime;
        break;
    case SourceType::Udp: setUdpFields(run.udp); break;
    case SourceType::Srt: setSrtFields(run.srt); break;
    }
    suppressCaptureOnce_ = !run.capture; // a clip being played stays uncaptured
    uiLog()->info("Running the last analysis again");
    startAnalysis();
}

bool App::fieldsMatchLastRun() const
{
    if (!lastRun_ || lastRun_->type != sourceType_) return false;
    switch (sourceType_) {
    case SourceType::File: return lastRun_->path == pathBuf_ && lastRun_->realtime == realtime_;
    case SourceType::Udp: return core::toUrl(lastRun_->udp) == core::toUrl(udpEndpointFromFields());
    case SourceType::Srt: return core::toUrl(lastRun_->srt, true) == core::toUrl(srtEndpointFromFields(), true);
    }
    return false;
}

void App::openSource(const std::string& source)
{
    if (core::looksLikeUdpUrl(source) || core::looksLikeSrtUrl(source))
        openUrl(source);
    else
        openFile(source);
}

void App::refreshInterfaces() { interfaces_ = core::listIpv4Interfaces(); }

int App::interfaceIndex(const std::string& address)
{
    if (address.empty()) return 0;
    refreshInterfaces();
    for (std::size_t i = 0; i < interfaces_.size(); ++i)
        if (interfaces_[i].address == address) return static_cast<int>(i) + 1;
    // Not a current local address; keep it anyway so the error is visible.
    interfaces_.push_back({"(not found)", address});
    return static_cast<int>(interfaces_.size());
}

core::SrtEndpoint App::srtEndpointFromFields() const
{
    core::SrtEndpoint ep;
    ep.mode = static_cast<core::SrtMode>(srtMode_);
    ep.host = srtHost_;
    ep.port = static_cast<std::uint16_t>(std::clamp(srtPort_, 0, 65535));
    if (srtAdapter_ > 0 && static_cast<std::size_t>(srtAdapter_) <= interfaces_.size())
        ep.adapter = interfaces_[static_cast<std::size_t>(srtAdapter_) - 1].address;
    ep.streamId = srtStreamId_;
    ep.passphrase = srtPassphrase_;
    static constexpr int kKeyLengths[] = {0, 16, 24, 32};
    ep.keyLength = kKeyLengths[std::clamp(srtKeyLength_, 0, 3)];
    ep.latencyMs = std::max(srtLatency_, 0);
    return ep;
}

core::UdpEndpoint App::udpEndpointFromFields() const
{
    core::UdpEndpoint ep;
    ep.address = udpAddress_;
    ep.port = static_cast<std::uint16_t>(std::clamp(udpPort_, 0, 65535));
    ep.source = udpSource_;
    if (udpInterface_ > 0 && static_cast<std::size_t>(udpInterface_) <= interfaces_.size())
        ep.interfaceAddress = interfaces_[static_cast<std::size_t>(udpInterface_) - 1].address;
    ep.encapsulation = static_cast<core::Encapsulation>(udpEncap_);
    return ep;
}

namespace {
std::pair<int, int> runKey(core::Indicator i, std::optional<core::Pid> pid)
{
    return {static_cast<int>(i), pid ? static_cast<int>(*pid) : -1};
}
} // namespace

void App::addError(const core::ErrorEvent& e)
{
    ++errorTotal_;
    const auto key = runKey(e.indicator, e.pid);
    if (auto it = openRuns_.find(key); it != openRuns_.end() && it->second >= errorRowBase_) {
        ErrorRow& row = errorRows_[static_cast<std::size_t>(it->second - errorRowBase_)];
        if (!row.closedAt || e.time <= *row.closedAt) { // still the same alarm
            row.last = std::max(row.last, e.time);
            row.detail = e.detail;
            ++row.count;
            return;
        }
    }
    errorRows_.push_back({e.time, e.time, e.indicator, e.pid, e.detail, 1, std::nullopt});
    openRuns_[key] = errorRowBase_ + errorRows_.size() - 1;
    while (errorRows_.size() > kMaxErrorRows) {
        errorTotal_ -= errorRows_.front().count;
        errorRows_.pop_front();
        ++errorRowBase_;
    }
}

void App::endErrorRun(const core::AlarmEvent& a)
{
    const auto it = openRuns_.find(runKey(a.indicator, a.pid));
    if (it == openRuns_.end() || it->second < errorRowBase_) return;
    ErrorRow& row = errorRows_[static_cast<std::size_t>(it->second - errorRowBase_)];
    if (!row.closedAt) row.closedAt = a.time;
}

void App::clearErrorRows()
{
    errorRows_.clear();
    errorRowBase_ = 0;
    openRuns_.clear();
    errorTotal_ = 0;
}

void App::resetHistories()
{
    alarmHistory_.clear();
    cues_.clear();
    clearErrorRows();
    errorFilter_ = -1;
    sampleTimes_.clear();
    sampleTotal_.clear();
    samplePids_.clear();
    inputError_.clear();
}

bool App::isInCaptureDir(const std::string& fileUtf8) const
{
    std::string trimmed = fileUtf8;
    std::erase(trimmed, '"');
    std::error_code ec;
    const auto dir = std::filesystem::weakly_canonical(pathFromUtf8(captureDir_), ec);
    if (ec || dir.empty()) return false;
    const auto file = std::filesystem::weakly_canonical(pathFromUtf8(trimmed), ec);
    if (ec) return false;
    // Windows paths compare case-insensitively.
    auto lower = [](std::filesystem::path p) {
        std::wstring s = p.make_preferred().wstring();
        for (auto& ch : s) ch = static_cast<wchar_t>(std::towlower(ch));
        return s;
    };
    const std::wstring d = lower(dir), f = lower(file.parent_path());
    return f == d || (f.size() > d.size() && f.starts_with(d) && (f[d.size()] == L'\\' || d.ends_with(L'\\')));
}

core::AnalyzerOptions App::analyzerOptions() const
{
    core::AnalyzerOptions o;
    o.priority3 = priority3_;
    return o;
}

void App::playClip(const std::filesystem::path& path)
{
    session_.stop();
    sourceType_ = SourceType::File;
    realtime_ = true;            // watch it at its own speed
    suppressCaptureOnce_ = true; // its alarms are the ones it was captured for
    std::snprintf(pathBuf_, sizeof(pathBuf_), "%s", utf8(path).c_str());
    startAnalysis();
}

void App::startAnalysis()
{
    std::string error;
    // A file path as typed, without surrounding quotes and whitespace.
    std::string filePath = pathBuf_;
    auto isJunk = [](char c) { return c == '"' || c == ' ' || c == '\t'; };
    while (!filePath.empty() && isJunk(filePath.front())) filePath.erase(filePath.begin());
    while (!filePath.empty() && isJunk(filePath.back())) filePath.pop_back();
    // The same source as the last run? For a file, the same path whatever the pacing.
    const bool sameSource = sourceType_ == SourceType::File
                                ? lastRun_ && lastRun_->type == SourceType::File && lastRun_->path == filePath
                                : fieldsMatchLastRun();

    // Error capture applies to the analysis about to start.
    // `allowed`: false for a clip (played, or anything in the captures folder: its
    // alarms are why it exists). `capturing`: what this run actually does.
    bool allowed = !suppressCaptureOnce_;
    if (allowed && sourceType_ == SourceType::File && isInCaptureDir(filePath)) {
        allowed = false;
        uiLog()->info("Not capturing: the file is in the captures folder");
    }
    // A file's clips are the same every time: don't capture them again into the same
    // folder. (A live input is different each time, so it's captured again.)
    const bool alreadyCaptured = sourceType_ == SourceType::File && sameSource && !lastRun_->capturedInto.empty() &&
                                 lastRun_->capturedInto == captureDir_;
    if (captureEnabled_ && allowed && alreadyCaptured)
        uiLog()->info("Not capturing: this file's clips are already in the captures folder");
    const bool capturing = captureEnabled_ && allowed && !alreadyCaptured;
    // Where this source's clips are: kept through re-runs that skip capturing.
    std::string capturedInto;
    if (capturing)
        capturedInto = captureDir_;
    else if (alreadyCaptured)
        capturedInto = lastRun_->capturedInto;
    captureOffReason_ = capturing          ? ""
                        : !captureEnabled_ ? "capture is off"
                        : !allowed         ? "this is a captured clip"
                                           : "re-run: this file's clips are already captured";
    if (capturing) {
        core::CaptureOptions options;
        options.directory = pathFromUtf8(captureDir_);
        session_.setCapture(options);
    } else {
        session_.setCapture(std::nullopt);
    }
    suppressCaptureOnce_ = false;
    const bool capture = allowed;
    session_.setContentChecks(contentChecks_ ? std::optional(video::ContentOptions{}) : std::nullopt);
    // The video starts over with the new input (stop the old input first: its
    // thread could otherwise restart the decoder). A re-run of the same source keeps
    // the chosen video PID; a new source goes back to Auto.
    session_.stop();
    video_.stop();
    videoActive_.reset();
    if (!sameSource) videoPid_.reset();
    // Audio likewise; it plays only when the input comes in real time.
    audio_.stop();
    resetAudioOut();
    audioActive_.reset();
    audioError_.clear();
    if (!sameSource) audioPid_.reset();
    audioAllowed_ = sourceType_ != SourceType::File || realtime_;
    videoWanted_ = videoPid_ ? static_cast<int>(*videoPid_) : -1;
    havePicture_ = false;
    videoDrained_ = false;
    if (sourceType_ == SourceType::File) {
        const std::string& path = filePath;
        if (path.empty()) {
            inputError_ = "Enter a file path, click Browse..., or drop a file on the window.";
            return;
        }
        resetHistories();
        core::FileRunOptions options;
        options.realtime = realtime_;
        if (!session_.startFile(pathFromUtf8(path), options, analyzerOptions(), &error))
            inputError_ = error;
        else
        {
            lastRun_.emplace();
            lastRun_->type = SourceType::File;
            lastRun_->path = path;
            lastRun_->realtime = realtime_;
            lastRun_->capture = capture;
            lastRun_->capturedInto = capturedInto;
        }
    } else if (sourceType_ == SourceType::Srt) {
        const core::SrtEndpoint fields = srtEndpointFromFields();
        const auto ep = core::parseSrtUrl(core::toUrl(fields, true), &error);
        if (!ep || fields.port == 0) {
            inputError_ = ep ? "Enter a port (1-65535)." : error;
            return;
        }
        resetHistories();
        if (!session_.startSrt(*ep, analyzerOptions(), &error))
            inputError_ = error;
        else
        {
            lastRun_.emplace();
            lastRun_->type = SourceType::Srt;
            lastRun_->srt = *ep;
            lastRun_->capture = capture;
        }
    } else {
        // Validate the fields by round-tripping through the URL parser.
        const core::UdpEndpoint fields = udpEndpointFromFields();
        const auto ep = core::parseUdpUrl(core::toUrl(fields), &error);
        if (!ep || fields.port == 0) {
            inputError_ = ep ? "Enter a port (1-65535)." : error;
            return;
        }
        resetHistories();
        if (!session_.startUdp(*ep, analyzerOptions(), &error))
            inputError_ = error;
        else
        {
            lastRun_.emplace();
            lastRun_->type = SourceType::Udp;
            lastRun_->udp = *ep;
            lastRun_->capture = capture;
        }
    }
    snap_ = session_.snapshot();
    lastSnapshot_ = std::chrono::steady_clock::now();
}

void App::pollSession()
{
    const auto now = std::chrono::steady_clock::now();
    if (now - lastSnapshot_ >= kSnapshotInterval || session_.state() != snap_.state) {
        snap_ = session_.snapshot();
        lastSnapshot_ = now;
    }
    updateAudio(); // first: the video is shown by the audio clock
    updateVideo();

    std::vector<core::CueEvent> cues;
    session_.drainCues(cues);
    for (auto& c : cues)
        if (!c.info || c.info->commandType != 0x00) cues_.push_back(std::move(c)); // splice_null: a heartbeat
    while (cues_.size() > core::Analyzer::kMaxCues) cues_.pop_front();

    std::vector<core::CaptureClip> clips;
    session_.drainClips(clips);
    for (auto& clip : clips) clips_.push_back(std::move(clip));
    if (clips_.size() > 1000)
        clips_.erase(clips_.begin(), clips_.begin() + static_cast<std::ptrdiff_t>(clips_.size() - 1000));

    // Clips deleted (or moved) outside the app drop off the list; checked once a second.
    if (!clips_.empty() && now - lastClipCheck_ >= std::chrono::seconds(1)) {
        lastClipCheck_ = now;
        const auto before = clips_.size();
        std::erase_if(clips_, [](const core::CaptureClip& c) {
            std::error_code ec;
            return c.error.empty() && !std::filesystem::exists(c.path, ec) && !ec;
        });
        if (clips_.size() != before)
            uiLog()->debug("{} captured clip(s) no longer in the folder; removed from the list", before - clips_.size());
    }

    // Errors drained before alarms (a clear then never arrives ahead of its run's errors),
    // then applied merged by time, an error before an alarm at the same time: a clear
    // ends its run before any later error in the same poll can join it.
    std::vector<core::ErrorEvent> errors;
    session_.drainErrors(errors);
    const std::size_t alarmsBefore = alarmHistory_.size();
    session_.drainAlarms(alarmHistory_);
    for (std::size_t i = 0, j = alarmsBefore; i < errors.size() || j < alarmHistory_.size();) {
        if (j >= alarmHistory_.size() || (i < errors.size() && errors[i].time <= alarmHistory_[j].time)) {
            addError(errors[i++]);
        } else {
            if (alarmHistory_[j].transition == core::AlarmTransition::Cleared) endErrorRun(alarmHistory_[j]);
            ++j;
        }
    }
    if (alarmHistory_.size() > kMaxAlarmHistory)
        alarmHistory_.erase(alarmHistory_.begin(),
                            alarmHistory_.begin() + static_cast<std::ptrdiff_t>(alarmHistory_.size() - kMaxAlarmHistory));

    std::vector<app::BitrateSample> samples;
    session_.drainBitrateSamples(samples);
    for (const auto& s : samples) {
        const std::size_t index = sampleTimes_.size();
        sampleTimes_.push_back(seconds(s.time));
        sampleTotal_.push_back(s.total / 1e6);
        for (const auto& [pid, bps] : s.pids) {
            auto& series = samplePids_[pid];
            series.resize(index, 0.0); // a PID that appears late starts at zero
            series.push_back(bps / 1e6);
        }
        for (auto& [pid, series] : samplePids_) series.resize(index + 1, 0.0);
    }
    if (sampleTimes_.size() > kMaxSamples) {
        const auto drop = static_cast<std::ptrdiff_t>(sampleTimes_.size() - kMaxSamples);
        sampleTimes_.erase(sampleTimes_.begin(), sampleTimes_.begin() + drop);
        sampleTotal_.erase(sampleTotal_.begin(), sampleTotal_.begin() + drop);
        for (auto& [pid, series] : samplePids_) series.erase(series.begin(), series.begin() + drop);
    }
}

// Picks the PID to decode from the PMTs and uploads new pictures to the texture.
void App::updateVideo()
{
    // The chosen PID, or in Auto the first video stream of the PMTs. In Auto, a
    // decoder the packet tap already started on a video stream (the first to appear in
    // the stream, maybe not the first program's) is kept, rather than restarted.
    std::optional<VideoChoice> choice, running;
    bool allPmtsKnown = !snap_.programs.empty();
    const auto runningPid = video_.pid();
    for (const auto& [num, prog] : snap_.programs) {
        if (!prog.pmt) {
            allPmtsKnown = false;
            continue;
        }
        for (const auto& es : prog.pmt->streams) {
            if (video::codecForStreamType(es.streamType) == video::Codec::None) continue;
            if (!running && runningPid == es.pid) running = VideoChoice{es.pid, es.streamType};
            if (!choice && (!videoPid_ || *videoPid_ == es.pid)) choice = VideoChoice{es.pid, es.streamType};
        }
    }
    if (!videoPid_ && running) choice = running;
    videoWanted_ = videoPid_ ? static_cast<int>(*videoPid_) : -1;
    if (choice) {
        // In Auto the packet tap has usually started it already; (re)start only for
        // a different PID or stream type (a manual choice, or a new PMT).
        const bool sameType = !videoActive_ || videoActive_->pid != choice->pid ||
                              videoActive_->streamType == choice->streamType;
        if (video_.pid() != choice->pid || !sameType) {
            video_.start(choice->pid, choice->streamType);
            havePicture_ = false;
        }
    } else if (videoPid_ && runningPid && allPmtsKnown) {
        // The chosen PID isn't in the PMTs. (Until they are all known — the snapshot
        // lags the input — the packet tap may rightly have started it already.)
        video_.stop();
        havePicture_ = false;
    }
    videoActive_ = choice;
    // A file that finished: decode what is still in the pipeline.
    if (snap_.state == app::SessionState::Finished && videoActive_ && !videoDrained_) {
        video_.endOfStream();
        videoDrained_ = true;
    }

    if (!video_.takePicture(picture_, audioClock())) return;
    havePicture_ = true;
    const SDL_Colorspace space =
        picture_.bt709 ? (picture_.fullRange ? SDL_COLORSPACE_BT709_FULL : SDL_COLORSPACE_BT709_LIMITED)
                       : (picture_.fullRange ? SDL_COLORSPACE_BT601_FULL : SDL_COLORSPACE_BT601_LIMITED);
    if (!videoTexture_ || videoTexWidth_ != picture_.width || videoTexHeight_ != picture_.height ||
        videoTexColorspace_ != static_cast<int>(space)) {
        if (videoTexture_) SDL_DestroyTexture(videoTexture_);
        const SDL_PropertiesID props = SDL_CreateProperties();
        SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_FORMAT_NUMBER, SDL_PIXELFORMAT_IYUV);
        SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_ACCESS_NUMBER, SDL_TEXTUREACCESS_STREAMING);
        SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_WIDTH_NUMBER, picture_.width);
        SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_HEIGHT_NUMBER, picture_.height);
        SDL_SetNumberProperty(props, SDL_PROP_TEXTURE_CREATE_COLORSPACE_NUMBER, space);
        videoTexture_ = SDL_CreateTextureWithProperties(renderer_, props);
        SDL_DestroyProperties(props);
        if (!videoTexture_) {
            uiLog()->error("Cannot create a {}x{} video texture: {}", picture_.width, picture_.height, SDL_GetError());
            havePicture_ = false;
            videoTexWidth_ = videoTexHeight_ = 0;
            return;
        }
        videoTexWidth_ = picture_.width;
        videoTexHeight_ = picture_.height;
        videoTexColorspace_ = static_cast<int>(space);
        uiLog()->debug("Video texture {}x{} ({})", picture_.width, picture_.height, picture_.bt709 ? "BT.709" : "BT.601");
    }
    const int chromaPitch = (picture_.width + 1) / 2;
    SDL_UpdateYUVTexture(videoTexture_, nullptr, picture_.y.data(), picture_.width, picture_.u.data(), chromaPitch,
                         picture_.v.data(), chromaPitch);
}

// Picks the audio PID (the chosen one, or in Auto the first audio stream we can
// decode in the video's program) and moves decoded audio to the playback device.
void App::updateAudio()
{
    std::optional<AudioChoice> choice;
    const bool analysing = snap_.state == app::SessionState::Running || snap_.state == app::SessionState::Finished;
    if (audioAllowed_ && !audioOff_ && analysing) {
        // The video's program, else the first one.
        std::optional<std::uint16_t> program;
        const auto videoPid = video_.pid();
        for (const auto& [num, prog] : snap_.programs) {
            if (!prog.pmt) continue;
            if (!program) program = num;
            if (videoPid && std::any_of(prog.pmt->streams.begin(), prog.pmt->streams.end(),
                                        [&](const core::ElementaryStream& es) { return es.pid == *videoPid; })) {
                program = num;
                break;
            }
        }
        std::optional<AudioChoice> firstAny;
        for (const auto& [num, prog] : snap_.programs) {
            if (!prog.pmt) continue;
            for (const auto& es : prog.pmt->streams) {
                const core::AudioCoding coding = core::audioCoding(es);
                if (coding == core::AudioCoding::None) continue;
                if (audioPid_) {
                    if (es.pid == *audioPid_ && !choice) choice = AudioChoice{es.pid, coding};
                } else if (program && num == *program) {
                    if (!firstAny) firstAny = AudioChoice{es.pid, coding};
                    if (!choice && video::AudioDecoder::canDecode(coding)) choice = AudioChoice{es.pid, coding};
                }
            }
        }
        if (!choice) choice = firstAny; // none we can decode: say so
    }
    const bool decodable = choice && video::AudioDecoder::canDecode(choice->coding);
    if (decodable) {
        if (audio_.pid() != choice->pid) {
            audio_.start(choice->pid, choice->coding);
            resetAudioOut();
        }
    } else if (audio_.pid()) {
        audio_.stop();
        resetAudioOut();
    }
    audioActive_ = choice;

    audioChunks_.clear();
    audio_.takeChunks(audioChunks_);
    constexpr std::int64_t kPtsMask = (std::int64_t{1} << 33) - 1;
    for (const auto& chunk : audioChunks_) {
        if (!audioStream_ || chunk.sampleRate != audioRate_ || chunk.channels != audioChannels_)
            if (!openAudioOut(chunk.sampleRate, chunk.channels)) break;
        SDL_PutAudioStreamData(audioStream_, chunk.samples.data(),
                               static_cast<int>(chunk.samples.size() * sizeof(float)));
        if (chunk.pts)
            audioEndPts_ = (*chunk.pts + chunk.duration()) & kPtsMask;
        else if (audioEndPts_)
            audioEndPts_ = (*audioEndPts_ + chunk.duration()) & kPtsMask;
    }
    if (!audioStream_) return;
    const double queued = audioQueuedSeconds();
    if (queued > kAudioMaxQueue) {
        // Far more than it can catch up on (a burst, or pacing that ran ahead): drop
        // the backlog rather than fall behind the pictures.
        uiLog()->debug("Audio: {:.2f} s queued; dropping the backlog", queued);
        SDL_ClearAudioStream(audioStream_);
    }
    if (!audioPlaying_ && audioQueuedSeconds() >= kAudioPrebuffer) {
        SDL_ResumeAudioStreamDevice(audioStream_);
        audioPlaying_ = true;
        audioQueueAverage_ = audioQueuedSeconds();
    } else if (audioPlaying_ && audioQueuedSeconds() <= 0.0) {
        SDL_PauseAudioStreamDevice(audioStream_); // ran dry: buffer again before playing on
        audioPlaying_ = false;
    }
    // The input's clock and the sound card's never quite agree (ffmpeg -re ran 4% fast):
    // play up to 5% faster or slower to keep about kAudioTarget queued. Averaged over
    // about a second, as audio arrives in bursts.
    if (audioPlaying_) {
        audioQueueAverage_ += (audioQueuedSeconds() - audioQueueAverage_) * 0.02;
        const double ratio = std::clamp(1.0 + (audioQueueAverage_ - kAudioTarget) * 0.2, 0.95, 1.05);
        SDL_SetAudioStreamFrequencyRatio(audioStream_, static_cast<float>(ratio));
    }
    SDL_SetAudioStreamGain(audioStream_, audioMuted_ ? 0.0f : audioVolume_); // muted still keeps the clock
}

bool App::openAudioOut(int sampleRate, int channels)
{
    const SDL_AudioSpec spec{SDL_AUDIO_F32, channels, sampleRate};
    if (audioStream_) {
        // A new format: what was queued in the old one is dropped.
        SDL_ClearAudioStream(audioStream_);
        if (!SDL_SetAudioStreamFormat(audioStream_, &spec, nullptr)) {
            uiLog()->error("Audio: cannot change the format to {} Hz, {} channels: {}", sampleRate, channels, SDL_GetError());
            return false;
        }
    } else {
        if (!audioError_.empty()) return false; // failed already in this analysis
        if (!SDL_WasInit(SDL_INIT_AUDIO) && !SDL_InitSubSystem(SDL_INIT_AUDIO)) {
            audioError_ = SDL_GetError();
            uiLog()->error("Audio: cannot start SDL audio: {}", audioError_);
            return false;
        }
        audioStream_ = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, nullptr, nullptr);
        if (!audioStream_) {
            audioError_ = SDL_GetError();
            uiLog()->error("Audio: cannot open the playback device: {}", audioError_);
            return false;
        }
        const char* name = SDL_GetAudioDeviceName(SDL_GetAudioStreamDevice(audioStream_));
        uiLog()->info("Audio: playing on \"{}\" (driver {})", name ? name : "default device",
                      SDL_GetCurrentAudioDriver() ? SDL_GetCurrentAudioDriver() : "?");
    }
    audioRate_ = sampleRate;
    audioChannels_ = channels;
    SDL_PauseAudioStreamDevice(audioStream_);
    audioPlaying_ = false;
    audioEndPts_.reset();
    return true;
}

void App::resetAudioOut()
{
    audioChunks_.clear();
    audioEndPts_.reset();
    audioPlaying_ = false;
    if (!audioStream_) return;
    SDL_ClearAudioStream(audioStream_);
    SDL_PauseAudioStreamDevice(audioStream_);
    SDL_SetAudioStreamFrequencyRatio(audioStream_, 1.0f);
}

double App::audioQueuedSeconds() const
{
    if (!audioStream_ || audioRate_ <= 0 || audioChannels_ <= 0) return 0.0;
    const int bytes = SDL_GetAudioStreamQueued(audioStream_);
    return bytes > 0 ? bytes / (4.0 * audioChannels_ * audioRate_) : 0.0;
}

std::optional<std::int64_t> App::audioClock() const
{
    if (!audioStream_ || !audioPlaying_ || !audioEndPts_) return std::nullopt;
    constexpr std::int64_t kPtsMask = (std::int64_t{1} << 33) - 1;
    const auto queuedTicks = static_cast<std::int64_t>(audioQueuedSeconds() * 90'000.0);
    return (*audioEndPts_ - queuedTicks) & kPtsMask;
}

void App::showOpenDialog()
{
    static const SDL_DialogFileFilter kFilters[] = {
        {"Transport streams", "ts;m2ts;mts;trp"},
        {"All files", "*"},
    };
    SDL_ShowOpenFileDialog(
        [](void* userdata, const char* const* files, int) {
            if (!files || !files[0]) return; // cancelled or failed
            auto* self = static_cast<App*>(userdata);
            std::lock_guard lock(self->dialogMutex_);
            self->dialogPath_ = files[0];
        },
        this, window_, kFilters, 2, nullptr, false);
}

// ---------------------------------------------------------------------------
// Frame, menus, layout
// ---------------------------------------------------------------------------

void App::drawFrame()
{
    drawMenuBar();
    const ImGuiID dockspace = ImGui::DockSpaceOverViewport();
    if (!layoutChecked_ || resetLayout_) {
        // Build the default layout on first run (no saved layout), when the saved one
        // predates the current set of panels, or on request.
        ImGuiDockNode* node = ImGui::DockBuilderGetNode(dockspace);
        const bool outdated = node && node->IsSplitNode() && savedLayoutVersion_ < kLayoutVersion;
        if (outdated)
            uiLog()->info("Saved layout is version {}, current is {}: rebuilding the default layout",
                          savedLayoutVersion_, kLayoutVersion);
        if (resetLayout_ || outdated || !node || !node->IsSplitNode())
            buildDefaultLayout(dockspace);
        else
            dockNewWindows();
        savedLayoutVersion_ = kLayoutVersion; // written to the ini from now on
        layoutChecked_ = true;
        resetLayout_ = false;
    }

    drawInputPanel();
    drawOverviewPanel();
    drawTr101290Panel();
    drawPidPanel();
    drawAlarmsPanel();
    drawBitratePanel();
    drawLogPanel();
    drawVideoPanel();
    drawCapturesPanel();

    if (showImGuiDemo_) ImGui::ShowDemoWindow(&showImGuiDemo_);
    if (showImPlotDemo_) ImPlot::ShowDemoWindow(&showImPlotDemo_);
}

//  +---------+-----------------+----------------------+
//  | Input   | TR 101 290/PIDs | Video                |
//  |---------|                 |                      |
//  |Overview +-----------------+----------------------+
//  |         | Alarms/Captures | Bitrate / Log        |
//  +---------+-----------------+----------------------+
// A panel with no saved position (added since the layout was saved) docks as a tab
// next to a related panel instead of opening as a floating window.
void App::dockNewWindows()
{
    static const struct {
        const char* window;
        const char* besides;
    } kPlaces[] = {
        {"Video", "PIDs"},
        {"Captures", "Alarms"},
        {"PIDs", "TR 101 290"},
        {"Log", "Bitrate"},
    };
    for (const auto& place : kPlaces) {
        if (ImGui::FindWindowSettingsByID(ImHashStr(place.window))) continue; // it has a saved place
        const ImGuiWindowSettings* ref = ImGui::FindWindowSettingsByID(ImHashStr(place.besides));
        if (!ref || !ref->DockId) continue;
        ImGui::DockBuilderDockWindow(place.window, ref->DockId);
        uiLog()->debug("Docked new panel {} beside {}", place.window, place.besides);
    }
}

void App::buildDefaultLayout(unsigned dockspaceId)
{
    const ImGuiID root = dockspaceId;
    ImGui::DockBuilderRemoveNode(root);
    ImGui::DockBuilderAddNode(root, ImGuiDockNodeFlags_DockSpace);
    ImGui::DockBuilderSetNodeSize(root, ImGui::GetMainViewport()->WorkSize);

    ImGuiID right = 0, leftBottom = 0, bottom = 0, topRight = 0, bottomRight = 0;
    const ImGuiID left = ImGui::DockBuilderSplitNode(root, ImGuiDir_Left, 0.24f, nullptr, &right);
    const ImGuiID leftTop = ImGui::DockBuilderSplitNode(left, ImGuiDir_Up, 0.42f, nullptr, &leftBottom);
    const ImGuiID top = ImGui::DockBuilderSplitNode(right, ImGuiDir_Up, 0.55f, nullptr, &bottom);
    const ImGuiID topLeft = ImGui::DockBuilderSplitNode(top, ImGuiDir_Left, 0.50f, nullptr, &topRight);
    const ImGuiID bottomLeft = ImGui::DockBuilderSplitNode(bottom, ImGuiDir_Left, 0.45f, nullptr, &bottomRight);

    ImGui::DockBuilderDockWindow("Input", leftTop);
    ImGui::DockBuilderDockWindow("Overview", leftBottom);
    ImGui::DockBuilderDockWindow("PIDs", topLeft);
    ImGui::DockBuilderDockWindow("TR 101 290", topLeft); // docked last: the visible tab
    ImGui::DockBuilderDockWindow("Video", topRight);
    ImGui::DockBuilderDockWindow("Captures", bottomLeft);
    ImGui::DockBuilderDockWindow("Alarms", bottomLeft);
    ImGui::DockBuilderDockWindow("Log", bottomRight);
    ImGui::DockBuilderDockWindow("Bitrate", bottomRight);
    ImGui::DockBuilderFinish(root);
    uiLog()->debug("Built default panel layout");
}

void App::drawMenuBar()
{
    if (!ImGui::BeginMainMenuBar()) return;
    if (ImGui::BeginMenu("File")) {
        if (ImGui::MenuItem("Open TS file...", "Ctrl+O")) showOpenDialog();
        if (ImGui::MenuItem("Receive UDP/RTP stream...")) {
            sourceType_ = SourceType::Udp;
            ImGui::SetWindowFocus("Input");
        }
        if (ImGui::MenuItem("Receive SRT stream...")) {
            sourceType_ = SourceType::Srt;
            ImGui::SetWindowFocus("Input");
        }
        if (ImGui::MenuItem("Stop analysis", nullptr, false, snap_.state == app::SessionState::Running))
            session_.stop();
        if (ImGui::MenuItem(snap_.state == app::SessionState::Running ? "Restart analysis" : "Run again", "F5", false,
                            lastRun_.has_value()))
            runAgain();
        ImGui::Separator();
        if (ImGui::MenuItem("Open log folder")) openLogFolder();
        if (ImGui::MenuItem("Open captures folder")) openFolder(pathFromUtf8(captureDir_));
        ImGui::Separator();
        if (ImGui::MenuItem("Exit", "Alt+F4")) running_ = false;
        ImGui::EndMenu();
    }
    if (ImGui::BeginMenu("View")) {
        if (ImGui::MenuItem("Reset layout")) resetLayout_ = true;
        ImGui::EndMenu();
    }
    if (ImGui::BeginMenu("Help")) {
        ImGui::MenuItem("ImGui demo", nullptr, &showImGuiDemo_);
        ImGui::MenuItem("ImPlot demo", nullptr, &showImPlotDemo_);
        ImGui::EndMenu();
    }
    ImGui::EndMainMenuBar();

    if (ImGui::IsKeyChordPressed(ImGuiMod_Ctrl | ImGuiKey_O)) showOpenDialog();
    if (ImGui::IsKeyPressed(ImGuiKey_F5, false) && lastRun_) runAgain();
}

} // namespace vid::ui

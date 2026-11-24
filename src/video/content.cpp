#include "video/content.h"

#include "core/log.h"

#include <algorithm>
#include <cmath>
#include <format>

namespace vid::video {

namespace {

constexpr int kStep = 4;               // luma subsampling for the picture checks
constexpr int kRegionsX = 16, kRegionsY = 9;
constexpr double kNominalFrame = 0.04; // media time a picture adds when its PTS can't be used
constexpr double kEpsilon = 1e-6;      // durations summed from frame steps land a hair short

// b - a in 90 kHz ticks, across the 33-bit wrap.
std::int64_t ptsDelta(std::int64_t b, std::int64_t a)
{
    constexpr std::int64_t kWrap = std::int64_t{1} << 33;
    std::int64_t d = (b - a) % kWrap;
    if (d > kWrap / 2) d -= kWrap;
    if (d < -kWrap / 2) d += kWrap;
    return d;
}

const char* captionKindsText(std::uint8_t kinds)
{
    switch (kinds & (kCaptions608 | kCaptions708)) {
    case kCaptions608: return "CEA-608";
    case kCaptions708: return "CEA-708";
    case kCaptions608 | kCaptions708: return "CEA-608/708";
    }
    return "none";
}

} // namespace

// ---------------------------------------------------------------------------
// ContentAnalyzer

ContentAnalyzer::ContentAnalyzer(ContentOptions options) : options_(options) {}

void ContentAnalyzer::emit(core::Indicator i, core::Pid pid, bool raised, std::string detail)
{
    findings_.push_back({i, pid, raised, std::move(detail)});
}

void ContentAnalyzer::picture(core::Pid pid, const Picture& p)
{
    if (p.width <= 0 || p.height <= 0 || p.y.size() < static_cast<std::size_t>(p.width) * static_cast<std::size_t>(p.height))
        return;
    Video& v = video_[pid];

    // Media time: from the PTS where it moves forward plausibly, else a nominal frame.
    double dt = kNominalFrame;
    if (p.pts && v.lastPts) {
        const double d = static_cast<double>(ptsDelta(*p.pts, *v.lastPts)) / 90'000.0;
        if (d >= 0 && d <= 1.0) dt = d;
    }
    if (p.pts) v.lastPts = p.pts;
    if (v.pictures > 0) v.t += dt;
    ++v.pictures;
    const double t = v.t;

    // Subsampled luma: mean, black share.
    const int sw = (p.width + kStep - 1) / kStep, sh = (p.height + kStep - 1) / kStep;
    sample_.resize(static_cast<std::size_t>(sw) * static_cast<std::size_t>(sh));
    const double level = p.fullRange ? options_.blackLevel * 255.0 : 16.0 + options_.blackLevel * 219.0;
    std::uint64_t sum = 0, dark = 0;
    for (int y = 0; y < sh; ++y) {
        const std::uint8_t* row = p.y.data() + static_cast<std::size_t>(y * kStep) * static_cast<std::size_t>(p.width);
        for (int x = 0; x < sw; ++x) {
            const std::uint8_t l = row[x * kStep];
            sample_[static_cast<std::size_t>(y) * static_cast<std::size_t>(sw) + static_cast<std::size_t>(x)] = l;
            sum += l;
            if (l <= level) ++dark;
        }
    }
    const double n = static_cast<double>(sample_.size());
    v.luma = static_cast<double>(sum) / n;
    v.black = static_cast<double>(dark) >= options_.blackRatio * n;

    // C.1 black.
    if (v.black) {
        if (!v.blackSince) v.blackSince = t;
        if (!v.blackAlarm && t - *v.blackSince >= options_.blackSeconds - kEpsilon) {
            v.blackAlarm = true;
            emit(core::Indicator::BlackPicture, pid, true,
                 std::format("black for {:.1f} s (mean luma {:.0f})", t - *v.blackSince, v.luma));
        }
    } else {
        v.blackSince.reset();
        if (v.blackAlarm) {
            v.blackAlarm = false;
            emit(core::Indicator::BlackPicture, pid, false);
        }
    }

    // C.2 frozen: every region's mean absolute difference from the reference picture.
    bool changed = !v.hasReference || v.refWidth != sw || v.refHeight != sh || v.black;
    if (!changed) {
        double regionSum[kRegionsY][kRegionsX] = {};
        int regionCount[kRegionsY][kRegionsX] = {};
        for (int y = 0; y < sh; ++y) {
            const int ry = y * kRegionsY / sh;
            const std::size_t base = static_cast<std::size_t>(y) * static_cast<std::size_t>(sw);
            for (int x = 0; x < sw; ++x) {
                const int rx = x * kRegionsX / sw;
                regionSum[ry][rx] += std::abs(int{sample_[base + static_cast<std::size_t>(x)]} -
                                              int{v.reference[base + static_cast<std::size_t>(x)]});
                ++regionCount[ry][rx];
            }
        }
        for (int ry = 0; ry < kRegionsY && !changed; ++ry)
            for (int rx = 0; rx < kRegionsX; ++rx)
                if (regionCount[ry][rx] && regionSum[ry][rx] / regionCount[ry][rx] > options_.freezeDifference) {
                    changed = true;
                    break;
                }
    }
    if (changed) {
        v.reference = sample_;
        v.refWidth = sw;
        v.refHeight = sh;
        v.hasReference = true;
        v.stillSince = t;
        if (v.frozenAlarm) {
            v.frozenAlarm = false;
            emit(core::Indicator::FrozenPicture, pid, false);
        }
    } else if (!v.frozenAlarm && t - v.stillSince >= options_.freezeSeconds - kEpsilon) {
        v.frozenAlarm = true;
        emit(core::Indicator::FrozenPicture, pid, true, std::format("picture unchanged for {:.1f} s", t - v.stillSince));
    }

    // C.5 captions: only once a PID has carried some.
    if (p.captions) {
        v.captions |= p.captions;
        v.lastCaption = t;
        if (v.captionAlarm) {
            v.captionAlarm = false;
            emit(core::Indicator::CaptionsMissing, pid, false);
        }
    } else if (v.captions && !v.captionAlarm && t - v.lastCaption >= options_.captionLossSeconds - kEpsilon) {
        v.captionAlarm = true;
        emit(core::Indicator::CaptionsMissing, pid, true,
             std::format("no captions for {:.1f} s ({} before)", t - v.lastCaption, captionKindsText(v.captions)));
    }
}

void ContentAnalyzer::audio(core::Pid pid, const AudioChunk& c)
{
    auto& slot = audio_[pid];
    if (!slot) slot = std::make_unique<Audio>(options_.loudnessWindow);
    Audio& a = *slot;
    a.meter.feed(c);
    const AudioMeter::Reading r = a.meter.read();

    // C.3 silence: every channel.
    if (!r.channels.empty()) {
        double quietest = r.channels.front().silentFor;
        bool anySound = false;
        for (const auto& ch : r.channels) {
            quietest = std::min(quietest, ch.silentFor);
            anySound = anySound || ch.silentFor == 0.0;
        }
        if (!a.silenceAlarm && quietest >= options_.silenceSeconds - kEpsilon) {
            a.silenceAlarm = true;
            emit(core::Indicator::AudioSilence, pid, true,
                 std::format("silent for {:.1f} s: {} below {:.0f} dBFS", quietest,
                             r.channels.size() == 1 ? std::string("the channel") : std::format("all {} channels", r.channels.size()),
                             AudioMeter::kSilenceDb));
        } else if (a.silenceAlarm && anySound) {
            a.silenceAlarm = false;
            emit(core::Indicator::AudioSilence, pid, false);
        }
    }

    // C.4 loudness over the recent window; unset (silence, a new format) clears it.
    if (r.recent) {
        const double off = *r.recent - options_.loudnessTarget;
        if (!a.loudnessAlarm && std::fabs(off) > options_.loudnessTolerance) {
            a.loudnessAlarm = true;
            emit(core::Indicator::LoudnessError, pid, true,
                 std::format("{:.1f} LUFS over the last {:.0f} s: {:+.1f} LU from the {:.0f} LUFS target", *r.recent,
                             options_.loudnessWindow, off, options_.loudnessTarget));
        } else if (a.loudnessAlarm && std::fabs(off) <= std::max(0.0, options_.loudnessTolerance - 0.5)) {
            a.loudnessAlarm = false;
            emit(core::Indicator::LoudnessError, pid, false);
        }
    } else if (a.loudnessAlarm) {
        a.loudnessAlarm = false;
        emit(core::Indicator::LoudnessError, pid, false);
    }
}

void ContentAnalyzer::remove(core::Pid pid)
{
    if (const auto it = video_.find(pid); it != video_.end()) {
        if (it->second.blackAlarm) emit(core::Indicator::BlackPicture, pid, false);
        if (it->second.frozenAlarm) emit(core::Indicator::FrozenPicture, pid, false);
        if (it->second.captionAlarm) emit(core::Indicator::CaptionsMissing, pid, false);
        video_.erase(it);
    }
    if (const auto it = audio_.find(pid); it != audio_.end()) {
        if (it->second->silenceAlarm) emit(core::Indicator::AudioSilence, pid, false);
        if (it->second->loudnessAlarm) emit(core::Indicator::LoudnessError, pid, false);
        audio_.erase(it);
    }
}

void ContentAnalyzer::takeFindings(std::vector<ContentFinding>& out)
{
    out.insert(out.end(), std::make_move_iterator(findings_.begin()), std::make_move_iterator(findings_.end()));
    findings_.clear();
}

std::optional<VideoContent> ContentAnalyzer::video(core::Pid pid) const
{
    const auto it = video_.find(pid);
    if (it == video_.end()) return std::nullopt;
    const Video& v = it->second;
    VideoContent c;
    c.pid = pid;
    c.pictures = v.pictures;
    c.luma = v.luma;
    c.black = v.black;
    c.blackFor = v.blackSince ? v.t - *v.blackSince : 0.0;
    c.stillFor = v.hasReference ? v.t - v.stillSince : 0.0;
    c.captions = v.captions;
    if (v.captions) c.captionsAgo = v.t - v.lastCaption;
    return c;
}

std::optional<AudioMeter::Reading> ContentAnalyzer::levels(core::Pid pid) const
{
    const auto it = audio_.find(pid);
    if (it == audio_.end()) return std::nullopt;
    return it->second->meter.read();
}

// ---------------------------------------------------------------------------
// ContentMonitor

ContentStreams contentStreams(const std::map<std::uint16_t, core::ProgramInfo>& programs)
{
    ContentStreams s;
    for (const auto& [num, prog] : programs) {
        if (!prog.pmt) continue;
        for (const auto& es : prog.pmt->streams) {
            if (codecForStreamType(es.streamType) != Codec::None) {
                s.video.emplace(es.pid, es.streamType);
                continue;
            }
            const core::AudioCoding coding = core::audioCoding(es);
            if (AudioDecoder::canDecode(coding)) s.audio.emplace(es.pid, coding);
        }
    }
    return s;
}

ContentMonitor::ContentMonitor(ContentOptions options)
    : options_(options), table_(std::make_shared<const Table>()), analyzer_(options)
{
    thread_ = std::thread([this] { loop(); });
}

ContentMonitor::~ContentMonitor()
{
    {
        std::lock_guard lock(mutex_);
        stop_ = true;
    }
    cv_.notify_all();
    if (thread_.joinable()) thread_.join();
    table_.store(std::make_shared<const Table>());
}

void ContentMonitor::setStreams(const ContentStreams& streams)
{
    if (streams == streams_) return;
    const auto current = table_.load();
    auto next = std::make_shared<Table>();
    std::vector<core::Pid> removed;
    for (const auto& [pid, type] : streams.video) {
        const auto it = std::find_if(current->video.begin(), current->video.end(),
                                     [&](const auto& e) { return e->pid == pid && e->streamType == type; });
        if (it != current->video.end()) {
            next->video.push_back(*it);
            continue;
        }
        auto e = std::make_shared<VideoEntry>();
        e->pid = pid;
        e->streamType = type;
        // Monitoring every video PID: few threads each, and only the pictures others refer to.
        e->decoder.setOptions({.threads = 2, .skipNonReference = true});
        e->decoder.start(pid, type);
        next->video.push_back(std::move(e));
    }
    for (const auto& [pid, coding] : streams.audio) {
        const auto it = std::find_if(current->audio.begin(), current->audio.end(),
                                     [&](const auto& e) { return e->pid == pid && e->coding == coding; });
        if (it != current->audio.end()) {
            next->audio.push_back(*it);
            continue;
        }
        auto e = std::make_shared<AudioEntry>();
        e->pid = pid;
        e->coding = coding;
        e->decoder.start(pid, coding);
        next->audio.push_back(std::move(e));
    }
    for (const auto& e : current->video)
        if (std::none_of(next->video.begin(), next->video.end(), [&](const auto& n) { return n == e; })) removed.push_back(e->pid);
    for (const auto& e : current->audio)
        if (std::none_of(next->audio.begin(), next->audio.end(), [&](const auto& n) { return n == e; })) removed.push_back(e->pid);
    core::coreLog()->debug("Content checks: {} video and {} audio PIDs", next->video.size(), next->audio.size());
    table_.store(std::move(next));
    streams_ = streams;
    std::lock_guard lock(mutex_);
    removed_.insert(removed_.end(), removed.begin(), removed.end());
}

void ContentMonitor::pushPacket(std::span<const std::uint8_t> packet, core::Pid pid)
{
    const auto t = table_.load();
    for (const auto& e : t->video)
        if (e->pid == pid) {
            e->decoder.pushPacket(packet, pid);
            return;
        }
    for (const auto& e : t->audio)
        if (e->pid == pid) {
            e->decoder.pushPacket(packet, pid);
            return;
        }
}

void ContentMonitor::endOfStream()
{
    for (const auto& e : table_.load()->video) e->decoder.endOfStream();
}

void ContentMonitor::loop()
{
    std::unique_lock lock(mutex_);
    while (!stop_) {
        cv_.wait_for(lock, std::chrono::milliseconds(40), [&] { return stop_; });
        if (stop_) break;
        lock.unlock();
        analyse();
        lock.lock();
    }
}

void ContentMonitor::analyse()
{
    const auto t = table_.load();
    for (const auto& e : t->video) {
        while (e->decoder.takeOldest(e->work)) {
            {
                std::lock_guard lock(mutex_);
                analyzer_.picture(e->pid, e->work);
            }
            std::lock_guard lock(e->latestMutex);
            std::swap(e->latest, e->work); // the older buffers go back to the decoder
        }
    }
    std::vector<AudioChunk> chunks;
    for (const auto& e : t->audio) {
        chunks.clear();
        e->decoder.takeChunks(chunks);
        std::lock_guard lock(mutex_);
        for (const auto& c : chunks) analyzer_.audio(e->pid, c);
    }
    // After this table's pictures: a PID removed meanwhile clears for good.
    std::lock_guard lock(mutex_);
    for (const core::Pid pid : removed_) analyzer_.remove(pid);
    removed_.clear();
}

void ContentMonitor::takeFindings(std::vector<ContentFinding>& out)
{
    std::lock_guard lock(mutex_);
    analyzer_.takeFindings(out);
}

ContentStatus ContentMonitor::status() const
{
    ContentStatus s;
    s.options = options_;
    const auto t = table_.load();
    for (const auto& e : t->video) {
        VideoContent v;
        {
            std::lock_guard lock(mutex_);
            v = analyzer_.video(e->pid).value_or(VideoContent{});
        }
        v.pid = e->pid;
        v.decoder = e->decoder.stats();
        s.video.push_back(std::move(v));
    }
    for (const auto& e : t->audio) {
        AudioContent a;
        a.pid = e->pid;
        a.coding = e->coding;
        a.decoder = e->decoder.stats();
        std::lock_guard lock(mutex_);
        if (auto r = analyzer_.levels(e->pid)) a.levels = std::move(*r);
        s.audio.push_back(std::move(a));
    }
    return s;
}

bool ContentMonitor::latestPicture(std::optional<core::Pid> pid, Picture& out, std::uint64_t number, core::Pid* shown) const
{
    const auto t = table_.load();
    for (const auto& e : t->video) {
        if (pid && e->pid != *pid) continue;
        if (shown) *shown = e->pid;
        std::lock_guard lock(e->latestMutex);
        if (e->latest.y.empty() || e->latest.number <= number) return false;
        out = e->latest;
        return true;
    }
    return false;
}

} // namespace vid::video

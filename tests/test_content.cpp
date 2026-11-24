// Content checks: BS.1770 loudness in the audio meter, and ContentAnalyzer's black,
// frozen, silence, loudness and caption judgements on synthetic pictures and audio;
// the monitor and the session on the test clips.

#include "app/session.h"
#include "video/audio_meter.h"
#include "video/content.h"

#include <doctest/doctest.h>

#include <chrono>
#include <cmath>
#include <filesystem>
#include <numbers>
#include <thread>

using namespace vid;
using core::Indicator;

namespace {

// `seconds` of a 1 kHz sine at `amplitude` on each of `channels` channels, 48 kHz.
video::AudioChunk sine(double seconds, double amplitude, int channels = 2, double phase = 0.0)
{
    video::AudioChunk c;
    c.sampleRate = 48000;
    c.channels = channels;
    const auto frames = static_cast<std::size_t>(seconds * c.sampleRate);
    c.samples.resize(frames * static_cast<std::size_t>(channels));
    for (std::size_t i = 0; i < frames; ++i) {
        const auto v = static_cast<float>(amplitude * std::sin(2 * std::numbers::pi * 1000.0 * static_cast<double>(i) / 48000.0 + phase));
        for (int k = 0; k < channels; ++k) c.samples[i * static_cast<std::size_t>(channels) + static_cast<std::size_t>(k)] = v;
    }
    return c;
}

// Feeds `seconds` of audio in 20 ms chunks (as a decoder delivers it).
void feedAudio(video::ContentAnalyzer& a, core::Pid pid, double seconds, double amplitude)
{
    const video::AudioChunk chunk = sine(0.02, amplitude);
    for (int i = 0; i < static_cast<int>(std::lround(seconds / 0.02)); ++i) a.audio(pid, chunk);
}

// A 64x36 picture: a gradient (not black), or flat at `luma`.
video::Picture picture(std::int64_t pts, std::optional<int> luma = std::nullopt)
{
    video::Picture p;
    p.width = 64;
    p.height = 36;
    p.pts = pts;
    p.y.resize(64 * 36);
    for (int y = 0; y < 36; ++y)
        for (int x = 0; x < 64; ++x) p.y[static_cast<std::size_t>(y * 64 + x)] = static_cast<std::uint8_t>(luma ? *luma : 40 + 2 * x + y);
    p.u.assign(32 * 18, 128);
    p.v.assign(32 * 18, 128);
    return p;
}

std::vector<video::ContentFinding> findings(video::ContentAnalyzer& a)
{
    std::vector<video::ContentFinding> out;
    a.takeFindings(out);
    return out;
}

constexpr std::int64_t kFrame = 3600; // 25 fps in 90 kHz

} // namespace

TEST_CASE("loudness: BS.1770 readings of a 1 kHz sine")
{
    // A full-scale 1 kHz sine on one channel reads -3.01 LUFS (BS.1770-4, by design).
    video::AudioMeter mono;
    mono.feed(sine(5.0, 1.0, 1));
    auto r = mono.read();
    REQUIRE(r.momentary);
    CHECK(*r.momentary == doctest::Approx(-3.01).epsilon(0.005));
    CHECK(*r.shortTerm == doctest::Approx(-3.01).epsilon(0.005));
    CHECK(*r.integrated == doctest::Approx(-3.01).epsilon(0.01));

    // Stereo at -23 dBFS: 3 dB louder than one channel, so -23 LUFS.
    video::AudioMeter stereo(10.0);
    const double a = std::pow(10.0, -23.0 / 20.0);
    stereo.feed(sine(5.0, a));
    r = stereo.read();
    CHECK(*r.integrated == doctest::Approx(-23.0).epsilon(0.005));
    CHECK_FALSE(r.recent); // the 10 s window isn't full yet
    stereo.feed(sine(5.0, a));
    r = stereo.read();
    REQUIRE(r.recent);
    CHECK(*r.recent == doctest::Approx(-23.0).epsilon(0.005));

    // Silence: below the absolute gate, so no loudness at all; it doesn't drag the integrated down.
    stereo.feed(sine(5.0, 0.0));
    r = stereo.read();
    CHECK_FALSE(r.momentary);
    CHECK_FALSE(r.shortTerm);
    CHECK(*r.integrated == doctest::Approx(-23.0).epsilon(0.005));

    // 5.1: the LFE doesn't count, surrounds weigh 1.41.
    const auto w = video::AudioMeter::channelWeights(6);
    CHECK(w == std::vector<double>{1.0, 1.0, 1.0, 0.0, 1.41, 1.41});
}

TEST_CASE("content: black pictures raise C.1 after 2 s, and clear when the picture returns")
{
    video::ContentAnalyzer a;
    std::int64_t pts = 1000;
    for (int i = 0; i < 25; ++i, pts += kFrame) a.picture(0x100, picture(pts));
    CHECK(findings(a).empty());
    for (int i = 0; i < 50; ++i, pts += kFrame) a.picture(0x100, picture(pts, 16)); // 1.96 s of black: not yet
    CHECK(findings(a).empty());
    a.picture(0x100, picture(pts, 18)); // 2.0 s (near black still counts)
    pts += kFrame;
    auto f = findings(a);
    REQUIRE(f.size() == 1);
    CHECK(f[0].indicator == Indicator::BlackPicture);
    CHECK(f[0].raised);
    CHECK(f[0].pid == 0x100);
    CHECK(f[0].detail.starts_with("black for 2.0 s"));
    CHECK(a.video(0x100)->black);

    for (int i = 0; i < 200; ++i, pts += kFrame) a.picture(0x100, picture(pts, 16)); // black but not "frozen" too
    CHECK(findings(a).empty());

    a.picture(0x100, picture(pts));
    f = findings(a);
    REQUIRE(f.size() == 1);
    CHECK(f[0].indicator == Indicator::BlackPicture);
    CHECK_FALSE(f[0].raised);

    SUBCASE("full range: black is 0, and within 10% of the range counts")
    {
        video::ContentAnalyzer b;
        for (int i = 0; i < 60; ++i) {
            auto p = picture(i * kFrame, 20);
            p.fullRange = true;
            b.picture(1, p);
        }
        CHECK(findings(b).size() == 1);
    }
}

TEST_CASE("content: a still picture raises C.2 after 5 s; coding noise doesn't break it, a change in one region does")
{
    video::ContentAnalyzer a;
    std::int64_t pts = 0;
    for (int i = 0; i < 125; ++i, pts += kFrame) {
        auto p = picture(pts);
        if (i % 12 == 0) // an I picture: a little noise everywhere
            for (auto& l : p.y) l = static_cast<std::uint8_t>(l + ((&l - p.y.data()) % 3) - 1);
        a.picture(0x100, p);
    }
    CHECK(findings(a).empty()); // 4.96 s
    a.picture(0x100, picture(pts));
    pts += kFrame;
    auto f = findings(a);
    REQUIRE(f.size() == 1);
    CHECK(f[0].indicator == Indicator::FrozenPicture);
    CHECK(f[0].raised);
    CHECK(f[0].detail == "picture unchanged for 5.0 s");

    // Something moves in one corner only (a ticker on a still): not frozen.
    auto p = picture(pts);
    for (int y = 0; y < 8; ++y)
        for (int x = 0; x < 8; ++x) p.y[static_cast<std::size_t>(y * 64 + x)] = 220;
    a.picture(0x100, p);
    f = findings(a);
    REQUIRE(f.size() == 1);
    CHECK_FALSE(f[0].raised);
    CHECK(a.video(0x100)->stillFor == 0.0);
}

TEST_CASE("content: moving pictures and PTS jumps")
{
    video::ContentAnalyzer a;
    std::int64_t pts = (std::int64_t{1} << 33) - 50 * kFrame; // wraps after 2 s
    for (int i = 0; i < 300; ++i, pts = (pts + kFrame) & ((std::int64_t{1} << 33) - 1)) {
        auto p = picture(pts);
        for (auto& l : p.y) l = static_cast<std::uint8_t>(l + (i % 2) * 30);
        a.picture(0x100, p);
    }
    CHECK(findings(a).empty());
    CHECK(a.video(0x100)->pictures == 300);

    // A PTS jump (a looped file) counts as one frame, not as minutes of still picture.
    video::ContentAnalyzer b;
    b.picture(1, picture(0));
    b.picture(1, picture(90'000 * 600));
    CHECK(b.video(1)->stillFor == doctest::Approx(0.04));
    CHECK(findings(b).empty());
}

TEST_CASE("content: captions that stop raise C.5; a PID that never had any doesn't")
{
    video::ContentAnalyzer a;
    std::int64_t pts = 0;
    auto feed = [&](int frames, bool captions) {
        for (int i = 0; i < frames; ++i, pts += kFrame) {
            auto p = picture(pts);
            for (int k = 0; k < 64 * 4; ++k) p.y[static_cast<std::size_t>(k)] = static_cast<std::uint8_t>((i % 2) * 200);
            p.captions = captions ? video::kCaptions608 : 0;
            a.picture(0x100, p);
            a.picture(0x200, picture(pts, 128 + (i % 2) * 60)); // no captions at all
        }
    };
    feed(25, true);
    feed(249, false);
    CHECK(findings(a).empty());
    feed(2, false);
    auto f = findings(a);
    REQUIRE(f.size() == 1);
    CHECK(f[0].indicator == Indicator::CaptionsMissing);
    CHECK(f[0].pid == 0x100);
    CHECK(f[0].detail.starts_with("no captions for 10.0 s (CEA-608 before)"));
    feed(1, true);
    f = findings(a);
    REQUIRE(f.size() == 1);
    CHECK_FALSE(f[0].raised);
    CHECK(a.video(0x100)->captions == video::kCaptions608);
}

TEST_CASE("content: silence raises C.3 after 5 s; loudness off target raises C.4")
{
    video::ContentOptions o;
    o.loudnessWindow = 10.0;
    video::ContentAnalyzer a(o);
    const double target = std::pow(10.0, -23.0 / 20.0); // -23 LUFS in stereo

    feedAudio(a, 0x101, 12.0, target);
    CHECK(findings(a).empty());
    REQUIRE(a.levels(0x101)->recent);
    CHECK(*a.levels(0x101)->recent == doctest::Approx(-23.0).epsilon(0.005));

    feedAudio(a, 0x101, 4.9, 0.0);
    CHECK(findings(a).empty());
    feedAudio(a, 0x101, 0.2, 0.0);
    auto f = findings(a);
    REQUIRE(f.size() == 1);
    CHECK(f[0].indicator == Indicator::AudioSilence);
    CHECK(f[0].detail == "silent for 5.0 s: all 2 channels below -60 dBFS");
    feedAudio(a, 0x101, 0.2, target);
    f = findings(a);
    REQUIRE(f.size() == 1);
    CHECK(f[0].indicator == Indicator::AudioSilence);
    CHECK_FALSE(f[0].raised);

    // 10 dB too loud: once the window says so (the gate ignores the silent part).
    feedAudio(a, 0x101, 10.0, target * std::pow(10.0, 10.0 / 20.0));
    f = findings(a);
    REQUIRE(f.size() == 1);
    CHECK(f[0].indicator == Indicator::LoudnessError);
    CHECK(f[0].raised);
    CHECK(f[0].detail.find("LUFS over the last 10 s") != std::string::npos);
    feedAudio(a, 0x101, 12.0, target);
    f = findings(a);
    REQUIRE(f.size() == 1);
    CHECK_FALSE(f[0].raised);

    // Silence again: C.3 only (the gate leaves it out of the loudness).
    feedAudio(a, 0x101, 6.0, 0.0);
    f = findings(a);
    REQUIRE(f.size() == 1);
    CHECK(f[0].indicator == Indicator::AudioSilence);
}

TEST_CASE("content: a removed PID clears its alarms")
{
    video::ContentAnalyzer a;
    for (int i = 0; i < 60; ++i) a.picture(7, picture(i * kFrame, 16));
    REQUIRE(findings(a).size() == 1);
    a.remove(7);
    const auto f = findings(a);
    REQUIRE(f.size() == 1);
    CHECK_FALSE(f[0].raised);
    CHECK_FALSE(a.video(7));
}

namespace {
std::string clip(const char* name) { return (std::filesystem::path(VIDALIZER_TEST_DATA) / name).string(); }

// Runs `file` in real time with content checks on; returns the snapshot once the
// monitor has had time to analyse what was decoded.
app::Snapshot runWithContent(const std::string& file)
{
    app::Session s;
    s.setContentChecks(video::ContentOptions{});
    core::FileRunOptions o;
    o.realtime = true;
    REQUIRE(s.startFile(file, o));
    for (int i = 0; i < 100 && s.state() == app::SessionState::Running; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    return s.snapshot();
}
} // namespace

TEST_CASE("content: the session decodes and analyses every stream of a real-time file")
{
    const auto snap = runWithContent(clip("h264_320x180.ts"));
    REQUIRE(snap.content);
    CHECK(snap.contentNote.empty());
    REQUIRE(snap.content->video.size() == 1);
    const auto& v = snap.content->video[0];
    CHECK(v.pid == 0x100);
    CHECK(v.pictures > 5); // B pictures are skipped
    CHECK_FALSE(v.black);
    CHECK(v.decoder.width == 320);
    for (std::size_t i = 0; i < core::kIndicatorCount; ++i)
        if (core::info(static_cast<Indicator>(i)).priority == core::kContentChecks) CHECK(snap.indicators[i].count == 0);

    const auto audio = runWithContent(clip("audio_4codecs.ts"));
    REQUIRE(audio.content);
    REQUIRE(audio.content->audio.size() == 4);
    for (const auto& a : audio.content->audio) {
        INFO("PID " << a.pid);
        CHECK(a.levels.seconds > 0.5);
        REQUIRE(a.levels.momentary);
        CHECK(*a.levels.momentary > -20.0);
    }
}

TEST_CASE("content: a file read at full speed isn't checked")
{
    app::Session s;
    s.setContentChecks(video::ContentOptions{});
    REQUIRE(s.startFile(clip("h264_320x180.ts"), core::FileRunOptions{}));
    while (s.state() == app::SessionState::Running) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    const auto snap = s.snapshot();
    CHECK_FALSE(snap.content);
    CHECK(snap.contentNote == "the file isn't read in real time");
}

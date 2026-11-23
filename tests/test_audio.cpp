// AudioDecoder on 1 s clips of a stereo sine tone (440 Hz left, 1 kHz right) in each
// coding; see tests/data/README.md. And the video decoder's pictures waiting for a clock.
#include "core/analyzer.h"
#include "video/audio_decoder.h"
#include "video/video_decoder.h"

#include <doctest/doctest.h>

#include <cmath>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <thread>

using namespace vid;
using namespace vid::core;
using namespace vid::video;
using namespace std::chrono_literals;

namespace {

std::vector<std::uint8_t> readClip(const char* name)
{
    std::ifstream in(std::filesystem::path(VIDALIZER_TEST_DATA) / name, std::ios::binary);
    REQUIRE_MESSAGE(in, name);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

Pid pidOf(const std::uint8_t* p) { return static_cast<Pid>(((p[1] & 0x1F) << 8) | p[2]); }

std::vector<ElementaryStream> streams(const std::vector<std::uint8_t>& ts)
{
    Analyzer a;
    a.feed(ts);
    std::vector<ElementaryStream> out;
    for (const auto& [num, prog] : a.programs())
        if (prog.pmt)
            for (const auto& es : prog.pmt->streams) out.push_back(es);
    return out;
}

template <class D> void pushAll(D& d, const std::vector<std::uint8_t>& ts)
{
    for (std::size_t i = 0; i + 188 <= ts.size(); i += 188) d.pushPacket({ts.data() + i, 188}, pidOf(&ts[i]));
}

template <class Pred> bool waitFor(Pred pred, std::chrono::milliseconds timeout)
{
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (!pred()) {
        if (std::chrono::steady_clock::now() > deadline) return false;
        std::this_thread::sleep_for(5ms);
    }
    return true;
}

// Zero crossings per second of one channel: about twice the tone's frequency (amplitude
// 0.125). With hysteresis, so the near-silence an AAC encoder starts with doesn't count.
double crossingsPerSecond(const std::vector<AudioChunk>& chunks, int channel)
{
    std::size_t crossings = 0, frames = 0;
    int sign = 0;
    for (const auto& c : chunks)
        for (std::size_t i = 0; i < c.frames(); ++i, ++frames) {
            const float v = c.samples[i * static_cast<std::size_t>(c.channels) + static_cast<std::size_t>(channel)];
            const int now = v > 0.03f ? 1 : v < -0.03f ? -1 : sign;
            if (sign != 0 && now != sign) ++crossings;
            sign = now;
        }
    return frames ? static_cast<double>(crossings) * chunks.front().sampleRate / static_cast<double>(frames) : 0.0;
}

} // namespace

TEST_CASE("AudioDecoder decodes MPEG audio, AAC (ADTS and LATM), AC-3 and E-AC-3")
{
    struct Case {
        const char* file;
        AudioCoding coding;
    };
    const Case cases[] = {
        {"audio_4codecs.ts", AudioCoding::Mpeg},    {"audio_4codecs.ts", AudioCoding::AacAdts},
        {"audio_4codecs.ts", AudioCoding::Ac3},     {"audio_4codecs.ts", AudioCoding::Eac3}, // as DVB 0x06
        {"audio_aac_latm.ts", AudioCoding::AacLatm},
    };
    for (const Case& tc : cases) {
        CAPTURE(tc.file);
        CAPTURE(audioCodingName(tc.coding));
        const auto ts = readClip(tc.file);
        std::optional<Pid> pid;
        for (const auto& es : streams(ts))
            if (audioCoding(es) == tc.coding) pid = es.pid;
        REQUIRE(pid);
        REQUIRE(AudioDecoder::canDecode(tc.coding));

        AudioDecoder d;
        REQUIRE(d.start(*pid, tc.coding));
        pushAll(d, ts);
        std::vector<AudioChunk> chunks;
        auto decodedTicks = [&] {
            d.takeChunks(chunks);
            std::int64_t t = 0;
            for (const auto& c : chunks) t += c.duration();
            return t;
        };
        // PES with a length are decoded as soon as complete: all but a frame or two arrive.
        REQUIRE_MESSAGE(waitFor([&] { return decodedTicks() >= 80'000; }, 10s), "decoded ", decodedTicks(),
                        " ticks, errors ", d.stats().decodeErrors, " ", d.stats().lastError);
        const AudioStats s = d.stats();
        CHECK(s.coding == tc.coding);
        CHECK(s.sampleRate == 48000);
        CHECK(s.decodeErrors == 0);
        REQUIRE_FALSE(chunks.empty());
        CHECK(chunks.front().channels == 2);
        CHECK(chunks.front().pts.has_value());
        // Each chunk follows the previous one.
        for (std::size_t i = 1; i < chunks.size(); ++i)
            if (chunks[i].pts && chunks[i - 1].pts)
                CHECK(std::abs(*chunks[i].pts - (*chunks[i - 1].pts + chunks[i - 1].duration())) <= 2);
        if (tc.coding != AudioCoding::AacLatm) { // two tones: 440 Hz left, 1 kHz right
            CHECK(crossingsPerSecond(chunks, 0) == doctest::Approx(880).epsilon(0.05));
            CHECK(crossingsPerSecond(chunks, 1) == doctest::Approx(2000).epsilon(0.05));
        } else {
            CHECK(crossingsPerSecond(chunks, 0) == doctest::Approx(880).epsilon(0.05));
        }
        d.stop();
        CHECK_FALSE(d.pid());
    }
}

TEST_CASE("AudioDecoder: DTS and other codings aren't decoded; decoded audio nobody takes is capped")
{
    AudioDecoder d;
    CHECK_FALSE(AudioDecoder::canDecode(AudioCoding::Dts));
    CHECK_FALSE(d.start(0x100, AudioCoding::Dts));
    CHECK_FALSE(d.pid());

    const auto ts = readClip("audio_4codecs.ts");
    Pid pid = 0;
    for (const auto& es : streams(ts))
        if (audioCoding(es) == AudioCoding::Mpeg) pid = es.pid;
    REQUIRE(d.start(pid, AudioCoding::Mpeg));
    for (int i = 0; i < 4; ++i) pushAll(d, ts); // 4 s of audio
    REQUIRE(waitFor([&] { return d.stats().frames >= 160; }, 10s)); // 1152-sample frames, ~41 per second
    std::vector<AudioChunk> chunks;
    d.takeChunks(chunks);
    std::int64_t ticks = 0;
    for (const auto& c : chunks) ticks += c.duration();
    CHECK(ticks <= AudioDecoder::kMaxPendingTicks + 3000);
    CHECK(d.stats().dropped > 0);
}

TEST_CASE("VideoDecoder: with a clock, a picture waits for its PTS")
{
    const auto ts = readClip("h264_320x180.ts");
    Pid pid = 0;
    std::uint8_t type = 0;
    for (const auto& es : streams(ts))
        if (codecForStreamType(es.streamType) != Codec::None) {
            pid = es.pid;
            type = es.streamType;
        }
    VideoDecoder d;
    REQUIRE(d.start(pid, type));
    pushAll(d, ts);
    d.endOfStream();
    REQUIRE(waitFor([&] { return d.stats().frames == 24; }, 10s));

    // The first picture shown is the first PES's (an I picture; the clip's B pictures come later).
    std::int64_t first = 0;
    for (std::size_t i = 0; i + 188 <= ts.size(); i += 188) {
        const std::uint8_t* p = &ts[i];
        if (pidOf(p) != pid || !(p[1] & 0x40)) continue;
        const std::uint8_t* pes = p + 4 + ((p[3] & 0x20) ? 1 + p[4] : 0);
        const std::uint8_t* t = pes + 9;
        first = (std::int64_t{(t[0] >> 1) & 7} << 30) | (std::int64_t{t[1]} << 22) | (std::int64_t{t[2] >> 1} << 15) |
                (std::int64_t{t[3]} << 7) | (t[4] >> 1);
        break;
    }
    Picture pic;
    CHECK_FALSE(d.takePicture(pic, first - 1));
    REQUIRE(d.takePicture(pic, first));
    REQUIRE(pic.pts);
    CHECK(*pic.pts == first);
    // More than 5 s away counts as a jump: due at once. (Not taken here.)
    // 25 fps: 3600 ticks per picture. Not yet due one tick before the next one.
    CHECK_FALSE(d.takePicture(pic, first + 3600 - 1));
    REQUIRE(d.takePicture(pic, first + 3600));
    CHECK(*pic.pts == first + 3600);
    // Half a second on: the pictures in between are skipped.
    REQUIRE(d.takePicture(pic, first + 45'000));
    CHECK(*pic.pts == first + 43'200);
    CHECK(d.stats().skipped >= 10);
    // Without a clock: the newest.
    REQUIRE(d.takePicture(pic));
    CHECK(*pic.pts >= first + 23 * 3600); // the last PES (dropped, unterminated) may be a B picture
    CHECK_FALSE(d.takePicture(pic));
}

// ---------------------------------------------------------------------------
// AudioMeter

#include "video/audio_meter.h"

#include <cmath>

namespace {
// `seconds` of stereo at 48 kHz: a 1 kHz sine of `amplitude` on the left, `right` on the right.
video::AudioChunk stereoSine(double seconds, float amplitude, float right)
{
    video::AudioChunk c;
    c.sampleRate = 48000;
    c.channels = 2;
    const auto frames = static_cast<std::size_t>(seconds * c.sampleRate);
    c.samples.resize(frames * 2);
    for (std::size_t i = 0; i < frames; ++i) {
        c.samples[2 * i] = amplitude * static_cast<float>(std::sin(2 * 3.14159265358979 * 1000.0 * static_cast<double>(i) / 48000.0));
        c.samples[2 * i + 1] = right;
    }
    return c;
}
} // namespace

TEST_CASE("audio meter: peak, RMS, silence and clipping")
{
    video::AudioMeter m;
    m.feed(stereoSine(1.0, 0.5f, 0.0f)); // left: sine at -6 dBFS peak; right: silent
    const auto r = m.read();
    REQUIRE(r.channels.size() == 2);
    CHECK(r.sampleRate == 48000);
    CHECK(r.seconds == doctest::Approx(1.0));
    CHECK(r.channels[0].peakDb == doctest::Approx(-6.02).epsilon(0.01));
    CHECK(r.channels[0].rmsDb == doctest::Approx(-9.03).epsilon(0.01)); // a sine's RMS is 3 dB under its peak
    CHECK(r.channels[0].holdDb == doctest::Approx(-6.02).epsilon(0.01));
    CHECK(r.channels[0].silentFor == 0.0);
    CHECK(r.channels[1].peakDb == video::AudioMeter::kFloorDb);
    CHECK(r.channels[1].silentFor == doctest::Approx(1.0));
    CHECK(r.clipped == 0);

    SUBCASE("the hold keeps a peak for 2 s; silence ends when sound comes")
    {
        m.feed(stereoSine(0.5, 0.05f, 0.25f)); // quieter left (-26 dB), right wakes up
        const auto q = m.read();
        CHECK(q.channels[0].peakDb == doctest::Approx(-26.0).epsilon(0.01));
        CHECK(q.channels[0].holdDb == doctest::Approx(-6.02).epsilon(0.01)); // still within 2 s
        CHECK(q.channels[1].silentFor == 0.0);
        m.feed(stereoSine(2.0, 0.05f, 0.25f));
        CHECK(m.read().channels[0].holdDb == doctest::Approx(-26.0).epsilon(0.01)); // the -6 dB peak aged out
    }
    SUBCASE("full-scale samples are counted")
    {
        m.feed(stereoSine(0.1, 1.2f, 0.0f));
        CHECK(m.read().clipped > 0);
        CHECK(m.read().channels[0].peakDb > 0.0);
    }
    SUBCASE("a new format starts over")
    {
        video::AudioChunk mono;
        mono.sampleRate = 44100;
        mono.channels = 1;
        mono.samples.assign(44100, 0.1f);
        m.feed(mono);
        const auto q = m.read();
        CHECK(q.channels.size() == 1);
        CHECK(q.sampleRate == 44100);
        CHECK(q.seconds == doctest::Approx(1.0));
        CHECK(q.channels[0].rmsDb == doctest::Approx(-20.0).epsilon(0.01));
    }
}

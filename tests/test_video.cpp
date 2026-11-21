#include "core/analyzer.h"
#include "video/video_decoder.h"

#include <doctest/doctest.h>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <set>
#include <thread>

using namespace vid;
using namespace vid::core;
using namespace vid::video;
using namespace std::chrono_literals;

namespace {

// Small clips made with ffmpeg from testsrc2 (1 s, 25 fps, 320x180); see tests/data/README.md.
std::vector<std::uint8_t> readClip(const char* name)
{
    std::ifstream in(std::filesystem::path(VIDALIZER_TEST_DATA) / name, std::ios::binary);
    REQUIRE_MESSAGE(in, name);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

Pid pidOf(const std::uint8_t* p) { return static_cast<Pid>(((p[1] & 0x1F) << 8) | p[2]); }

struct VideoStream {
    Pid pid = 0;
    std::uint8_t streamType = 0;
};

VideoStream findVideo(const std::vector<std::uint8_t>& ts)
{
    Analyzer a;
    a.feed(ts);
    for (const auto& [num, prog] : a.programs())
        if (prog.pmt)
            for (const auto& es : prog.pmt->streams)
                if (codecForStreamType(es.streamType) != Codec::None) return {es.pid, es.streamType};
    FAIL("no video stream");
    return {};
}

void pushAll(VideoDecoder& d, const std::vector<std::uint8_t>& ts)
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

std::size_t distinctValues(const std::vector<std::uint8_t>& plane)
{
    return std::set<std::uint8_t>(plane.begin(), plane.end()).size();
}

} // namespace

TEST_CASE("stream types map to codecs")
{
    CHECK(codecForStreamType(0x01) == Codec::Mpeg1);
    CHECK(codecForStreamType(0x02) == Codec::Mpeg2);
    CHECK(codecForStreamType(0x1B) == Codec::H264);
    CHECK(codecForStreamType(0x24) == Codec::Hevc);
    CHECK(codecForStreamType(0x0F) == Codec::None); // AAC audio
    VideoDecoder d;
    CHECK_FALSE(d.start(0x101, 0x0F));
    CHECK_FALSE(d.pid());
}

TEST_CASE("VideoDecoder decodes H.264, MPEG-2 and 10-bit HEVC clips")
{
    struct Case {
        const char* file;
        Codec codec;
        double aspect;
        const char* pixelFormat;
    };
    const Case cases[] = {
        {"h264_320x180.ts", Codec::H264, 320.0 / 180.0, "yuv420p"},
        // SAR 4:3 makes 2.37:1, which MPEG-2 can't signal: the encoder writes 2.21:1.
        {"mpeg2_320x180.ts", Codec::Mpeg2, 2.21, "yuv420p"},
        {"hevc10_320x180.ts", Codec::Hevc, 320.0 / 180.0, "yuv420p10le"},     // converted to 8-bit
    };
    for (const Case& tc : cases) {
        CAPTURE(tc.file);
        const auto ts = readClip(tc.file);
        const VideoStream vs = findVideo(ts);
        VideoDecoder d;
        REQUIRE(d.start(vs.pid, vs.streamType));
        CHECK(d.pid() == vs.pid);
        pushAll(d, ts);
        d.endOfStream(); // drain the frame-threading pipeline; the last (unterminated) PES is dropped

        const bool decoded = waitFor([&] { return d.stats().frames == 24; }, 10s);
        const DecoderStats s = d.stats();
        REQUIRE_MESSAGE(decoded, "frames ", s.frames, ", PES ", s.pesPackets, ", errors ", s.decodeErrors, " (",
                        s.lastError, ")");
        CHECK(s.codec == tc.codec);
        CHECK(s.pid == vs.pid);
        CHECK(s.width == 320);
        CHECK(s.height == 180);
        CHECK(s.displayAspect == doctest::Approx(tc.aspect).epsilon(0.01));
        CHECK(s.pixelFormat == tc.pixelFormat);
        CHECK(s.keyFrames >= 1);
        CHECK(s.decodeErrors == 0);
        CHECK(s.corruptFrames == 0);
        CHECK(s.pesPackets == 24); // of 25: the last one has no successor to end it

        Picture pic;
        REQUIRE(d.takePicture(pic));
        CHECK(pic.width == 320);
        CHECK(pic.height == 180);
        CHECK(pic.y.size() == 320u * 180u);
        CHECK(pic.u.size() == 160u * 90u);
        CHECK(pic.v.size() == pic.u.size());
        CHECK(pic.number >= 1);
        CHECK(pic.pts.has_value());
        CHECK_FALSE(pic.bt709); // SD-sized, unspecified colour space: BT.601
        CHECK(distinctValues(pic.y) > 50); // a real image, not a blank frame
        CHECK(distinctValues(pic.u) > 10);
        CHECK_FALSE(d.takePicture(pic)); // nothing newer yet

        d.stop();
        CHECK_FALSE(d.pid());
        REQUIRE(waitFor([&] { return d.stats().frames == 0; }, 2s));
    }
}

TEST_CASE("VideoDecoder keeps going through damaged H.264")
{
    auto ts = readClip("h264_320x180.ts");
    const VideoStream vs = findVideo(ts);
    // Remove a run of video packets from the middle of the clip.
    std::vector<std::uint8_t> damaged;
    std::size_t videoPackets = 0;
    for (std::size_t i = 0; i + 188 <= ts.size(); i += 188) {
        if (pidOf(&ts[i]) == vs.pid && (++videoPackets % 40) >= 30 && (videoPackets % 40) < 34) continue;
        damaged.insert(damaged.end(), ts.begin() + static_cast<std::ptrdiff_t>(i),
                       ts.begin() + static_cast<std::ptrdiff_t>(i + 188));
    }
    REQUIRE(damaged.size() < ts.size());

    VideoDecoder d;
    REQUIRE(d.start(vs.pid, vs.streamType));
    pushAll(d, damaged);
    d.endOfStream();
    REQUIRE(waitFor([&] { return d.stats().frames >= 15; }, 10s));
    std::this_thread::sleep_for(100ms);
    const DecoderStats s = d.stats();
    CHECK_MESSAGE(s.corruptFrames + s.decodeErrors > 0, "frames ", s.frames);
}

TEST_CASE("a clip cut in the middle of a picture doesn't end on a damaged picture")
{
    // Like an error-capture clip: the input stops partway through the last PES.
    const auto ts = readClip("h264_320x180.ts");
    const VideoStream vs = findVideo(ts);
    std::size_t lastStart = 0; // the last video packet starting a PES
    for (std::size_t i = 0; i + 188 <= ts.size(); i += 188)
        if (pidOf(&ts[i]) == vs.pid && (ts[i + 1] & 0x40)) lastStart = i;
    std::size_t cut = lastStart + 188; // keep that PES's first packet only
    while (cut < ts.size() && pidOf(&ts[cut]) != vs.pid) cut += 188;
    const std::vector<std::uint8_t> clipped(ts.begin(), ts.begin() + static_cast<std::ptrdiff_t>(cut));

    VideoDecoder d;
    REQUIRE(d.start(vs.pid, vs.streamType));
    pushAll(d, clipped);
    d.endOfStream();
    REQUIRE(waitFor([&] { return d.stats().frames == 24; }, 10s));
    std::this_thread::sleep_for(100ms); // nothing more should come
    const DecoderStats s = d.stats();
    CHECK(s.frames == 24);
    CHECK(s.corruptFrames == 0);
    CHECK(s.decodeErrors == 0);
    Picture pic;
    REQUIRE(d.takePicture(pic));
    CHECK_FALSE(pic.corrupt);
}

TEST_CASE("packets of other PIDs are ignored, and restarting resets the counters")
{
    const auto ts = readClip("h264_320x180.ts");
    const VideoStream vs = findVideo(ts);
    VideoDecoder d;
    REQUIRE(d.start(static_cast<Pid>(vs.pid + 1), vs.streamType)); // nothing on this PID
    pushAll(d, ts);
    std::this_thread::sleep_for(200ms);
    CHECK(d.stats().pesPackets == 0);

    REQUIRE(d.start(vs.pid, vs.streamType));
    pushAll(d, ts);
    d.endOfStream();
    REQUIRE(waitFor([&] { return d.stats().frames == 24; }, 10s));
    REQUIRE(d.start(vs.pid, vs.streamType)); // again: counters start over
    REQUIRE(waitFor([&] { return d.stats().frames == 0; }, 2s));
}

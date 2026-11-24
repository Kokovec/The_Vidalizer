// vidalizer-server: probe manager, JSON and the HTTP/WebSocket API.

#include "server/api.h"
#include "server/probes.h"

#include <civetweb.h>
#include <doctest/doctest.h>

#include <atomic>
#include <chrono>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace vid;
using namespace std::chrono_literals;

namespace {

const std::string kClip = std::string(VIDALIZER_TEST_DATA) + "/h264_320x180.ts";

bool waitFor(const std::function<bool()>& done, std::chrono::milliseconds timeout = 10s)
{
    const auto end = std::chrono::steady_clock::now() + timeout;
    while (!done()) {
        if (std::chrono::steady_clock::now() > end) return false;
        std::this_thread::sleep_for(10ms);
    }
    return true;
}

struct HttpResponse {
    int status = 0;
    std::string body;
};

HttpResponse http(int port, const char* method, const std::string& path, const std::string& body = {})
{
    char error[256] = {};
    mg_connection* conn = mg_download("127.0.0.1", port, 0, error, sizeof error,
                                      "%s %s HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Type: application/json\r\n"
                                      "Content-Length: %d\r\nConnection: close\r\n\r\n%s",
                                      method, path.c_str(), static_cast<int>(body.size()), body.c_str());
    HttpResponse r;
    if (!conn) {
        MESSAGE("HTTP client error: " << error);
        return r;
    }
    r.status = mg_get_response_info(conn)->status_code;
    char buf[8192];
    int n;
    while ((n = mg_read(conn, buf, sizeof buf)) > 0) r.body.append(buf, static_cast<std::size_t>(n));
    mg_close_connection(conn);
    return r;
}

} // namespace

TEST_CASE("server: probe config from JSON")
{
    std::string error;
    SUBCASE("defaults")
    {
        const auto c = server::probeConfigFromJson({{"source", "f.ts"}}, &error);
        REQUIRE(c);
        CHECK(c->source == "f.ts");
        CHECK_FALSE(c->realtime);
        CHECK(c->autostart);
        CHECK(c->priority3 == core::Priority3Mode::Auto);
    }
    SUBCASE("a pasted path loses its quotes and surrounding whitespace")
    {
        const auto c = server::probeConfigFromJson({{"source", R"(  "C:\Some Dir\f.ts")" "\r\n"}}, &error);
        REQUIRE(c);
        CHECK(c->source == R"(C:\Some Dir\f.ts)");
        CHECK(server::cleanSource("'udp://239.1.1.1:1234'") == "udp://239.1.1.1:1234");
        CHECK(server::cleanSource("\"unbalanced") == "\"unbalanced");
        CHECK_FALSE(server::probeConfigFromJson({{"source", " \"\" "}}, &error)); // nothing left
    }
    SUBCASE("an address:port without a scheme is UDP")
    {
        CHECK(server::normalizeSource("127.0.0.1:1234") == "udp://127.0.0.1:1234");
        CHECK(server::normalizeSource(" @:1234 ") == "udp://@:1234");
        CHECK(server::normalizeSource("239.1.1.1:5000?iface=10.0.0.2") == "udp://239.1.1.1:5000?iface=10.0.0.2");
        CHECK(server::normalizeSource("srt://h:9000") == "srt://h:9000");
        CHECK(server::normalizeSource(R"(C:\Download\f.ts)") == R"(C:\Download\f.ts)");
        CHECK(server::normalizeSource("C:1234") == "C:1234"); // a drive, not a host
        CHECK(server::normalizeSource("f.ts") == "f.ts");
        const auto c = server::probeConfigFromJson({{"source", "127.0.0.1:1234"}}, &error);
        REQUIRE(c);
        CHECK(c->source == "udp://127.0.0.1:1234");
    }
    SUBCASE("a source is required")
    {
        CHECK_FALSE(server::probeConfigFromJson({{"name", "x"}}, &error));
        CHECK(error.find("source") != std::string::npos);
    }
    SUBCASE("a bad URL is caught now, not at start")
    {
        CHECK_FALSE(server::probeConfigFromJson({{"source", "udp://239.1.1.1"}}, &error));
        CHECK_FALSE(error.empty());
    }
    SUBCASE("priority3 must be a mode")
    {
        CHECK_FALSE(server::probeConfigFromJson({{"source", "f.ts"}, {"priority3", "sometimes"}}, &error));
        const auto c = server::probeConfigFromJson({{"source", "f.ts"}, {"priority3", "off"}}, &error);
        REQUIRE(c);
        CHECK(c->priority3 == core::Priority3Mode::Off);
    }
}

TEST_CASE("server: probes run files side by side; events are buffered with seq numbers")
{
    server::ProbeManager probes;
    server::ProbeConfig c;
    c.source = kClip;
    const auto a = probes.add(c);
    const auto b = probes.add(c);
    REQUIRE(a);
    REQUIRE(b);
    CHECK(*a != *b);
    REQUIRE(waitFor([&] {
        probes.pump();
        return probes.summary(*a)->at("state") == "Finished" && probes.summary(*b)->at("state") == "Finished";
    }));
    probes.pump();

    const auto list = probes.list();
    REQUIRE(list.size() == 2);
    CHECK(list[0]["config"]["name"] == "Probe " + *a);
    CHECK(list[0]["run"] == 1);
    CHECK(list[0]["totalPackets"].get<std::uint64_t>() > 0);

    const auto snap = probes.snapshot(*a);
    REQUIRE(snap);
    CHECK((*snap)["state"] == "Finished");
    CHECK((*snap)["indicators"].size() == core::kIndicatorCount);
    CHECK_FALSE((*snap)["pids"].empty());
    REQUIRE((*snap)["programs"].size() == 1);
    CHECK((*snap)["programs"][0]["pmt"]["streams"][0]["streamTypeName"] == "H.264/AVC");

    // Errors (the clip has a PCR every 100 ms: twelve 2.3a errors).
    const auto ev = probes.events(*a, server::EventKind::Errors, 0, 100);
    REQUIRE(ev);
    REQUIRE_FALSE((*ev)["events"].empty());
    const auto next = (*ev)["next"].get<std::uint64_t>();
    CHECK((*ev)["events"].back()["seq"] == next);
    CHECK(probes.events(*a, server::EventKind::Errors, next, 100)->at("events").empty()); // nothing newer

    // A restart is a new run: old events go, seq numbers keep counting.
    REQUIRE(probes.start(*a));
    CHECK(probes.summary(*a)->at("run") == 2);
    CHECK(probes.events(*a, server::EventKind::Errors, 0, 100)->at("events").empty());
    REQUIRE(waitFor([&] {
        probes.pump();
        return probes.summary(*a)->at("state") == "Finished";
    }));
    probes.pump();
    const auto again = probes.events(*a, server::EventKind::Errors, 0, 100);
    REQUIRE_FALSE((*again)["events"].empty());
    CHECK((*again)["events"][0]["seq"].get<std::uint64_t>() > next);

    CHECK(probes.remove(*b));
    CHECK_FALSE(probes.remove(*b));
    CHECK(probes.list().size() == 1);
    CHECK_FALSE(probes.snapshot("nope"));
}

TEST_CASE("server: video as JPEG while someone watches")
{
    server::ProbeManager probes;
    server::ProbeConfig c;
    c.source = kClip; // H.264 320x180, 1 s
    c.realtime = true;
    c.autostart = false;
    const auto id = probes.add(c);
    REQUIRE(id);
    CHECK_FALSE(probes.latestPicture(*id)); // nobody watched: nothing decoded

    server::ProbeManager::VideoOptions o;
    o.maxWidth = 160;
    auto watch = probes.watchVideo(*id, o);
    REQUIRE(watch);
    REQUIRE(probes.start(*id));
    std::vector<std::uint8_t> jpeg;
    bool got = false;
    for (int i = 0; i < 50 && !got; ++i) got = watch->next(jpeg, 100ms);
    REQUIRE(got);
    REQUIRE(jpeg.size() > 100);
    CHECK(jpeg[0] == 0xFF); // JPEG SOI
    CHECK(jpeg[1] == 0xD8);
    const auto snap = probes.snapshot(*id);
    CHECK((*snap)["video"]["viewers"] == 1);
    CHECK((*snap)["video"]["codec"] == "H.264/AVC");
    CHECK((*snap)["programs"][0]["pmt"]["streams"][0]["video"] == "H.264/AVC");

    watch.reset(); // the last viewer: decoding stops, the last picture stays
    CHECK(probes.snapshot(*id)->at("video")["pid"].is_null());
    CHECK(probes.latestPicture(*id));
    CHECK_FALSE(probes.watchVideo("99", o));

    // Removing the probe ends a viewer's wait.
    auto again = probes.watchVideo(*id, o);
    REQUIRE(again);
    CHECK(probes.remove(*id));
    CHECK_FALSE(again->next(jpeg, 100ms));
    CHECK(again->closed());
}

TEST_CASE("server: audio meters while someone watches")
{
    server::ProbeManager probes;
    server::ProbeConfig c;
    c.source = std::string(VIDALIZER_TEST_DATA) + "/audio_4codecs.ts"; // MP2, AAC, AC-3, E-AC-3 sine tones
    c.realtime = true;
    c.autostart = false;
    c.content = false; // else the content checks meter every PID anyway
    const auto id = probes.add(c);
    REQUIRE(id);
    CHECK(probes.snapshot(*id)->at("audio")["pids"].empty()); // nobody watching

    auto watch = probes.watchAudio(*id);
    REQUIRE(watch);
    REQUIRE(probes.start(*id));
    // Wait until every PID has measured some audio.
    server::Json last;
    const bool measured = waitFor([&] {
        const auto a = probes.snapshot(*id)->at("audio");
        last = a;
        if (a["pids"].size() != 4) return false;
        for (const auto& p : a["pids"])
            if (p["seconds"].get<double>() < 0.2) return false;
        return true;
    }, 10s);
    REQUIRE_MESSAGE(measured, last.dump());
    const auto audio = probes.snapshot(*id)->at("audio");
    CHECK(audio["watchers"] == 1);
    for (const auto& p : audio["pids"]) {
        INFO(p.dump());
        REQUIRE_FALSE(p["levels"].empty());
        // ffmpeg's sine source: amplitude 1/8, about -18 dBFS
        CHECK(p["levels"][0]["peak"].get<double>() > -30.0);
        CHECK(p["levels"][0]["peak"].get<double>() < 0.0);
    }

    watch.reset(); // the last watcher: decoders stop, levels go
    CHECK(probes.snapshot(*id)->at("audio")["pids"].empty());
    CHECK_FALSE(probes.watchAudio("99"));
}

TEST_CASE("server: content checks meter every audio PID without a watcher, with loudness")
{
    server::ProbeManager probes;
    server::ProbeConfig c;
    c.source = std::string(VIDALIZER_TEST_DATA) + "/audio_4codecs.ts";
    c.realtime = true;
    const auto id = probes.add(c);
    REQUIRE(id);
    server::Json last;
    const bool measured = waitFor([&] {
        last = *probes.snapshot(*id);
        if (last["audio"]["pids"].size() != 4) return false;
        for (const auto& p : last["audio"]["pids"])
            if (!p["loudness"]["momentary"].is_number()) return false;
        return true;
    }, 10s);
    REQUIRE_MESSAGE(measured, last["audio"].dump());
    CHECK(last["content"]["active"] == true);
    CHECK(last["content"]["options"]["loudnessTarget"] == -23.0);
    CHECK(last["audio"]["watchers"] == 0);
    for (const auto& p : last["audio"]["pids"]) CHECK(p["loudness"]["momentary"].get<double>() > -30.0);

    // Off, or a file read at full speed: not checked, and the snapshot says why.
    const server::Json off = {{"content", false}};
    REQUIRE(probes.start(*id, nullptr, &off));
    CHECK(probes.snapshot(*id)->at("content")["note"] == "off");
    const server::Json fast = {{"content", true}, {"realtime", false}};
    REQUIRE(probes.start(*id, nullptr, &fast));
    CHECK(probes.snapshot(*id)->at("content")["note"] == "the file isn't read in real time");
    const auto report = probes.report(*id, "tr101290");
    REQUIRE(report);
    CHECK(report->find("Content checks") != std::string::npos);
    CHECK(report->find("Not checked: the file isn't read in real time.") != std::string::npos);
}

TEST_CASE("server: a restart can change settings (not the source)")
{
    server::ProbeConfig c;
    c.source = "f.ts";
    std::string error;
    REQUIRE(server::applyProbeChanges(c, {{"realtime", true}, {"priority3", "off"}}, &error));
    CHECK(c.realtime);
    CHECK(c.priority3 == core::Priority3Mode::Off);
    CHECK_FALSE(server::applyProbeChanges(c, {{"source", "g.ts"}}, &error));
    CHECK_FALSE(server::applyProbeChanges(c, {{"realtime", "yes"}}, &error)); // wrong type
    CHECK_FALSE(server::applyProbeChanges(c, {{"priority3", "maybe"}}, &error));
    CHECK(c.source == "f.ts");
    CHECK(c.realtime); // a rejected change leaves the config as it was

    server::ProbeManager probes;
    server::ProbeConfig clip;
    clip.source = kClip;
    const auto id = probes.add(clip);
    REQUIRE(id);
    REQUIRE(waitFor([&] { return probes.summary(*id)->at("state") == "Finished"; }));
    const server::Json changes = {{"realtime", true}};
    REQUIRE(probes.start(*id, &error, &changes));
    const auto s = probes.summary(*id);
    CHECK((*s)["run"] == 2);
    CHECK((*s)["config"]["realtime"] == true);
    CHECK((*s)["state"] == "Running"); // a 1 s clip in real time
    CHECK((*s)["startedAt"].get<std::int64_t>() > 0);
}

TEST_CASE("server: the web form's URLs parse to what was entered")
{
    // Built by web/src/lib/sources.ts (its tests check the same strings).
    const auto udp = core::parseUdpUrl("udp://10.0.0.9@232.1.1.1:5000?iface=192.168.1.20&encap=rtp");
    REQUIRE(udp);
    CHECK(udp->source == "10.0.0.9");
    CHECK(udp->address == "232.1.1.1");
    CHECK(udp->port == 5000);
    CHECK(udp->interfaceAddress == "192.168.1.20");
    CHECK(udp->encapsulation == core::Encapsulation::Rtp);
    const auto any = core::parseUdpUrl("udp://:1234");
    REQUIRE(any);
    CHECK(any->address.empty());

    const auto srt = core::parseSrtUrl(
        "srt://10.0.0.1:9000?mode=caller&streamid=%23!%3A%3Ar%3Dlive%2Ffeed%2Cm%3Drequest"
        "&passphrase=pa%26ss%20word%3D1&pbkeylen=32&latency=400");
    REQUIRE(srt);
    CHECK(srt->mode == core::SrtMode::Caller);
    CHECK(srt->streamId == "#!::r=live/feed,m=request");
    CHECK(srt->passphrase == "pa&ss word=1");
    CHECK(srt->keyLength == 32);
    CHECK(srt->latencyMs == 400);
    const auto listener = core::parseSrtUrl("srt://:9000?mode=listener");
    REQUIRE(listener);
    CHECK(listener->mode == core::SrtMode::Listener);
    CHECK(listener->host.empty());
}

TEST_CASE("server: plain-text reports")
{
    server::ProbeManager probes;
    server::ProbeConfig c;
    c.source = kClip; // twelve 2.3a errors (a PCR every 100 ms)
    c.name = "Clip / test";
    const auto id = probes.add(c);
    REQUIRE(id);
    REQUIRE(waitFor([&] {
        probes.pump();
        return probes.summary(*id)->at("state") == "Finished";
    }));
    probes.pump();

    std::string name;
    const auto stream = probes.report(*id, "stream", &name);
    REQUIRE(stream);
    CHECK(name.starts_with("vidalizer_Clip___test_stream_")); // file-safe
    CHECK(name.ends_with(".txt"));
    CHECK(stream->find("The Vidalizer - Stream information") != std::string::npos);
    CHECK(stream->find("Programs (1)") != std::string::npos);
    CHECK(stream->find("H.264/AVC") != std::string::npos);
    CHECK(stream->find("PIDs (") != std::string::npos);

    const auto tr = probes.report(*id, "tr101290");
    REQUIRE(tr);
    CHECK(tr->find("2.3a  PCR_repetition_error") != std::string::npos);
    CHECK(tr->find("Priority 2    : 12 errors") != std::string::npos);
    CHECK(tr->find("not checked") != std::string::npos); // ffmpeg's SDT alone isn't DVB

    const auto alarms = probes.report(*id, "alarms");
    REQUIRE(alarms);
    CHECK(alarms->find("Errors by indicator and PID (12 errors)") != std::string::npos);
    CHECK(alarms->find("RAISE") != std::string::npos);

    CHECK_FALSE(probes.report(*id, "nonsense"));
    CHECK_FALSE(probes.report("99", "stream"));
}

TEST_CASE("server: an SRT passphrase never leaves the server")
{
    const std::string url = "srt://10.0.0.1:9000?mode=caller&passphrase=secret-phrase-1&streamid=live";
    CHECK(server::displaySource(url).find("secret-phrase-1") == std::string::npos);
    CHECK(server::displaySource(url).find("*****") != std::string::npos);
    CHECK(server::displaySource("udp://239.1.1.1:1234") == "udp://239.1.1.1:1234");

    server::ProbeManager probes;
    server::ProbeConfig c;
    c.source = url;
    c.autostart = false;
    const auto id = probes.add(c);
    REQUIRE(id);
    CHECK(probes.list().dump().find("secret-phrase-1") == std::string::npos);
    CHECK(probes.summary(*id)->dump().find("secret-phrase-1") == std::string::npos);
}

TEST_CASE("server: a probe that can't start keeps its error")
{
    server::ProbeManager probes;
    server::ProbeConfig c;
    c.source = "C:/no/such/file.ts";
    const auto id = probes.add(c);
    REQUIRE(id);
    const auto s = probes.summary(*id);
    CHECK((*s)["state"] == "Failed");
    CHECK_FALSE((*s)["startError"].get<std::string>().empty());
}

TEST_CASE("server: HTTP API and WebSocket")
{
    server::ProbeManager probes;
    server::ApiServer api(probes);
    server::ApiServer::Options options;
    options.listen = "127.0.0.1:0"; // any free port
    std::string error;
    REQUIRE_MESSAGE(api.start(options, &error), error);
    const int port = api.port();
    REQUIRE(port > 0);

    SUBCASE("REST")
    {
        auto r = http(port, "GET", "/api/info");
        CHECK(r.status == 200);
        CHECK(server::Json::parse(r.body)["indicators"].size() == core::kIndicatorCount);

        r = http(port, "POST", "/api/probes", server::Json{{"source", kClip}, {"name", "clip"}}.dump());
        REQUIRE(r.status == 201);
        const std::string id = server::Json::parse(r.body)["id"];
        CHECK(server::Json::parse(r.body)["config"]["name"] == "clip");

        r = http(port, "POST", "/api/probes", R"({"name": "no source"})");
        CHECK(r.status == 400);
        CHECK(server::Json::parse(r.body)["error"].get<std::string>().find("source") != std::string::npos);
        r = http(port, "POST", "/api/probes", "not json");
        CHECK(r.status == 400);

        REQUIRE(waitFor([&] { return probes.summary(id)->at("state") == "Finished"; }));
        r = http(port, "GET", "/api/probes");
        CHECK(r.status == 200);
        CHECK(server::Json::parse(r.body).size() == 1);
        r = http(port, "GET", "/api/probes/" + id + "/snapshot");
        CHECK(r.status == 200);
        CHECK(server::Json::parse(r.body)["state"] == "Finished");
        probes.pump();
        r = http(port, "GET", "/api/probes/" + id + "/errors?since=0&limit=1");
        CHECK(r.status == 200);
        CHECK(server::Json::parse(r.body)["events"].size() == 1);

        CHECK(http(port, "GET", "/api/probes/99").status == 404);
        CHECK(http(port, "GET", "/api/nothing").status == 404);
        CHECK(http(port, "DELETE", "/api/probes/" + id).status == 204);
        CHECK(http(port, "GET", "/api/probes/" + id).status == 404);
        CHECK(http(port, "GET", "/").status == 200); // the status page (no web UI built here)
    }

    SUBCASE("WebSocket: hello, the probe list, and a subscribed probe's snapshots")
    {
        server::ProbeConfig c;
        c.source = kClip;
        const auto id = probes.add(c);
        REQUIRE(id);
        REQUIRE(waitFor([&] { return probes.summary(*id)->at("state") == "Finished"; }));

        struct Received {
            std::mutex mutex;
            std::vector<server::Json> messages;
            bool has(const std::string& type)
            {
                std::lock_guard lock(mutex);
                for (const auto& m : messages)
                    if (m.value("type", "") == type) return true;
                return false;
            }
        } received;
        char err[256] = {};
        mg_connection* ws = mg_connect_websocket_client(
            "127.0.0.1", port, 0, err, sizeof err, "/ws", nullptr,
            [](mg_connection*, int flags, char* data, std::size_t len, void* user) -> int {
                if ((flags & 0x0F) == MG_WEBSOCKET_OPCODE_TEXT) {
                    auto* r = static_cast<Received*>(user);
                    std::lock_guard lock(r->mutex);
                    r->messages.push_back(server::Json::parse(std::string_view(data, len), nullptr, false));
                }
                return 1;
            },
            nullptr, &received);
        REQUIRE_MESSAGE(ws, err);
        CHECK(waitFor([&] { return received.has("hello") && received.has("probes"); }, 5s));

        const std::string subscribe = server::Json{{"subscribe", server::Json::array({*id})}}.dump();
        mg_websocket_client_write(ws, MG_WEBSOCKET_OPCODE_TEXT, subscribe.data(), subscribe.size());
        // Snapshots go out on every second pump.
        CHECK(waitFor([&] {
            probes.pump();
            return received.has("snapshot");
        }, 5s));
        {
            std::lock_guard lock(received.mutex);
            for (const auto& m : received.messages)
                if (m.value("type", "") == "snapshot") {
                    CHECK(m["probe"] == *id);
                    CHECK(m["data"]["state"] == "Finished");
                    break;
                }
        }
        mg_close_connection(ws);
    }
    api.stop();
}

#include "app/session.h"
#include "core/analyzer.h"
#include "core/srt_input.h"
#include "ts_builder.h"

#include <doctest/doctest.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#endif

#include <access_control.h>
#include <srt.h>

#include <mutex>
#include <thread>

using namespace vid;
using namespace vid::core;
using namespace std::chrono_literals;

// ---------------------------------------------------------------------------
// URLs
// ---------------------------------------------------------------------------

TEST_CASE("SRT URL parsing")
{
    SUBCASE("a host means caller, no host means listener")
    {
        const auto caller = parseSrtUrl("srt://10.0.0.5:9000");
        REQUIRE(caller);
        CHECK(caller->mode == SrtMode::Caller);
        CHECK(caller->host == "10.0.0.5");
        CHECK(caller->port == 9000);
        CHECK(caller->latencyMs == 120);

        const auto listener = parseSrtUrl("srt://:9000");
        REQUIRE(listener);
        CHECK(listener->mode == SrtMode::Listener);
        CHECK(listener->host.empty());

        const auto vlc = parseSrtUrl("srt://@:9000");
        REQUIRE(vlc);
        CHECK(vlc->mode == SrtMode::Listener);
    }
    SUBCASE("explicit mode and options")
    {
        const auto ep = parseSrtUrl("SRT://192.168.1.10:7001?mode=listener&latency=500&passphrase=0123456789abc"
                                    "&pbkeylen=32");
        REQUIRE(ep);
        CHECK(ep->mode == SrtMode::Listener);
        CHECK(ep->host == "192.168.1.10");
        CHECK(ep->latencyMs == 500);
        CHECK(ep->passphrase == "0123456789abc");
        CHECK(ep->keyLength == 32);
    }
    SUBCASE("host names, adapter, timeout and a percent-encoded stream ID")
    {
        const auto ep = parseSrtUrl("srt://encoder.example:9000?adapter=192.168.1.10&timeout=1500"
                                    "&streamid=%23!%3A%3Ar%3Dlive%2Ffeed1%2Cm%3Drequest%26x");
        REQUIRE(ep);
        CHECK(ep->mode == SrtMode::Caller);
        CHECK(ep->host == "encoder.example");
        CHECK(ep->adapter == "192.168.1.10");
        CHECK(ep->connectTimeoutMs == 1500);
        CHECK(ep->streamId == "#!::r=live/feed1,m=request&x");
    }
    SUBCASE("errors")
    {
        std::string error;
        CHECK_FALSE(parseSrtUrl("udp://1.2.3.4:5", &error));
        CHECK_FALSE(parseSrtUrl("srt://1.2.3.4", &error));
        CHECK(error == "missing :port");
        CHECK_FALSE(parseSrtUrl("srt://1.2.3.4:9000?mode=rendezvous", &error));
        CHECK(error.find("rendezvous") != std::string::npos);
        CHECK_FALSE(parseSrtUrl("srt://1.2.3.4:9000?mode=sideways", &error));
        CHECK_FALSE(parseSrtUrl("srt://:9000?mode=caller", &error));
        CHECK(error == "caller mode needs a host to connect to");
        CHECK_FALSE(parseSrtUrl("srt://1.2.3.4:9000?passphrase=short", &error));
        CHECK(error == "the passphrase must be 10 to 79 characters");
        CHECK_FALSE(parseSrtUrl("srt://1.2.3.4:9000?pbkeylen=16", &error));
        CHECK_FALSE(parseSrtUrl("srt://1.2.3.4:9000?passphrase=0123456789&pbkeylen=20", &error));
        CHECK_FALSE(parseSrtUrl("srt://1.2.3.4:9000?latency=-1", &error));
        CHECK_FALSE(parseSrtUrl("srt://1.2.3.4:9000?bogus=1", &error));
        CHECK_FALSE(parseSrtUrl("srt://1.2.3.4:9000?streamid=%zz", &error));
        CHECK_FALSE(parseSrtUrl("srt://my.host:9000?mode=listener", &error)); // must be a local IP
    }
    SUBCASE("toUrl masks the passphrase unless asked, and round-trips")
    {
        const auto ep = parseSrtUrl("srt://10.0.0.5:9000?streamid=a%26b&passphrase=pass%26word12&latency=200");
        REQUIRE(ep);
        const std::string shown = toUrl(*ep);
        CHECK(shown.find("word12") == std::string::npos);
        CHECK(shown.find("passphrase=*****") != std::string::npos);
        const auto back = parseSrtUrl(toUrl(*ep, true));
        REQUIRE(back);
        CHECK(back->passphrase == "pass&word12");
        CHECK(back->streamId == "a&b");
        CHECK(back->latencyMs == 200);
        CHECK(back->mode == SrtMode::Caller);
        CHECK(toUrl(*parseSrtUrl("srt://:9000")) == "srt://:9000?mode=listener");
    }
}

// ---------------------------------------------------------------------------
// Loopback: SrtInput against a plain libsrt peer
// ---------------------------------------------------------------------------

namespace {

void startSrt()
{
    static const bool started = srt_startup() >= 0; // never cleaned up: srt_cleanup doesn't nest
    REQUIRE(started);
}

void setLive(SRTSOCKET s, const std::string& passphrase = {})
{
    const SRT_TRANSTYPE live = SRTT_LIVE;
    srt_setsockflag(s, SRTO_TRANSTYPE, &live, sizeof(live));
    if (!passphrase.empty()) srt_setsockflag(s, SRTO_PASSPHRASE, passphrase.data(), static_cast<int>(passphrase.size()));
    const int timeoutMs = 2000;
    srt_setsockflag(s, SRTO_CONNTIMEO, &timeoutMs, sizeof(timeoutMs));
}

sockaddr_in loopback(std::uint16_t port)
{
    sockaddr_in sa{};
    sa.sin_family = AF_INET;
    sa.sin_port = htons(port);
    inet_pton(AF_INET, "127.0.0.1", &sa.sin_addr);
    return sa;
}

// Blocking caller that sends TS messages.
struct RawCaller {
    SRTSOCKET s = SRT_INVALID_SOCK;
    int rejectReason = 0;
    bool connect(std::uint16_t port, const std::string& passphrase = {})
    {
        startSrt();
        s = srt_create_socket();
        setLive(s, passphrase);
        const sockaddr_in to = loopback(port);
        if (srt_connect(s, reinterpret_cast<const sockaddr*>(&to), sizeof(to)) == SRT_ERROR) {
            rejectReason = srt_getrejectreason(s);
            return false;
        }
        return true;
    }
    ~RawCaller() { close(); }
    void close()
    {
        if (s != SRT_INVALID_SOCK) srt_close(s);
        s = SRT_INVALID_SOCK;
    }
};

// Sends the messages in small bursts (live mode paces by timestamp; this just keeps
// the test quick without flooding the sender buffer).
void sendAll(SRTSOCKET s, const std::vector<test::Bytes>& messages)
{
    for (std::size_t i = 0; i < messages.size(); ++i) {
        srt_sendmsg2(s, reinterpret_cast<const char*>(messages[i].data()), static_cast<int>(messages[i].size()), nullptr);
        if (i % 20 == 19) std::this_thread::sleep_for(5ms);
    }
}

std::vector<test::Bytes> toMessages(const std::vector<test::Packet>& packets, std::size_t perMessage = 7)
{
    std::vector<test::Bytes> out;
    for (std::size_t i = 0; i < packets.size(); i += perMessage) {
        const auto end = std::min(packets.size(), i + perMessage);
        out.push_back(test::flatten({packets.begin() + static_cast<std::ptrdiff_t>(i),
                                     packets.begin() + static_cast<std::ptrdiff_t>(end)}));
    }
    return out;
}

std::vector<test::Bytes> sampleMessages() // 2000 packets = 286 messages
{
    test::StreamSpec spec;
    spec.programs = {test::defaultProgram()};
    spec.durationMs = 500;
    return toMessages(test::makeStream(spec));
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

// Runs an SrtInput on a thread, feeding an analyzer; stats readable under a lock.
struct Receiver {
    SrtInput input;
    Analyzer analyzer{[] {
        AnalyzerOptions o;
        o.clock = ClockSource::Arrival;
        return o;
    }()};
    std::mutex m;
    SrtStats stats;
    std::atomic<bool> stop{false};
    std::thread worker;

    void start()
    {
        worker = std::thread([this] {
            input.run(
                [this](std::span<const std::uint8_t> ts, Time t, const SrtStats& s) {
                    std::lock_guard lock(m);
                    analyzer.feed(ts, t);
                    stats = s;
                },
                [this](Time t, const SrtStats& s) {
                    std::lock_guard lock(m);
                    analyzer.advance(t);
                    stats = s;
                },
                stop);
        });
    }
    SrtStats get()
    {
        std::lock_guard lock(m);
        return stats;
    }
    ~Receiver()
    {
        stop = true;
        if (worker.joinable()) worker.join();
    }
};

} // namespace

TEST_CASE("SRT listener receives a caller's stream, rejects a second caller and accepts a reconnect")
{
    Receiver rx;
    SrtEndpoint ep;
    ep.mode = SrtMode::Listener;
    ep.host = "127.0.0.1";
    ep.port = 0; // any free port
    std::string error;
    REQUIRE_MESSAGE(rx.input.open(ep, &error), error);
    const std::uint16_t port = rx.input.boundPort();
    REQUIRE(port != 0);
    rx.start();

    const auto messages = sampleMessages();
    REQUIRE(messages.size() == 286);
    {
        RawCaller caller;
        REQUIRE(caller.connect(port));
        REQUIRE(waitFor([&] { return rx.get().state == SrtConnectionState::Connected; }, 2s));

        RawCaller second; // one caller at a time
        CHECK_FALSE(second.connect(port));
        CHECK(second.rejectReason == SRT_REJX_OVERLOAD);

        sendAll(caller.s, messages);
        REQUIRE(waitFor([&] { return rx.get().messages == messages.size(); }, 5s));
    }
    // The caller closed: back to listening, and the timeouts start running.
    REQUIRE(waitFor([&] { return rx.get().state == SrtConnectionState::Listening; }, 5s));

    auto s = rx.get();
    CHECK(s.connections == 1);
    CHECK(s.disconnects == 1);
    CHECK(s.failedAttempts >= 1); // the rejected second caller
    CHECK(s.peer.starts_with("127.0.0.1:"));
    CHECK(s.tsPacketsPerMessage == 2000 % 7);
    CHECK(s.nonTsMessages == 0);
    CHECK(s.packetsReceived >= messages.size());
    CHECK(s.packetsDropped == 0);
    {
        std::lock_guard lock(rx.m);
        CHECK(rx.analyzer.totalPackets() == 2000);
        CHECK(rx.analyzer.programs().size() == 1);
        CHECK(rx.analyzer.indicator(Indicator::ContinuityCountError).count == 0);
    }

    // A new caller is accepted; the stream continues (with a CC jump, as it restarts).
    RawCaller again;
    REQUIRE(again.connect(port));
    REQUIRE(waitFor([&] { return rx.get().connections == 2; }, 2s));
    sendAll(again.s, messages);
    REQUIRE(waitFor([&] { return rx.get().messages == 2 * messages.size(); }, 5s));
}

TEST_CASE("SRT caller connects with a passphrase and stream ID, and retries when refused")
{
    startSrt();
    // Plain listener on a free port, with encryption.
    const std::string secret = "correct horse battery";
    SRTSOCKET lsn = srt_create_socket();
    setLive(lsn, secret);
    sockaddr_in local = loopback(0);
    REQUIRE(srt_bind(lsn, reinterpret_cast<const sockaddr*>(&local), sizeof(local)) != SRT_ERROR);
    REQUIRE(srt_listen(lsn, 2) != SRT_ERROR);
    int len = sizeof(local);
    srt_getsockname(lsn, reinterpret_cast<sockaddr*>(&local), &len);
    const std::uint16_t port = ntohs(local.sin_port);

    SUBCASE("right passphrase")
    {
        Receiver rx;
        SrtEndpoint ep;
        ep.host = "127.0.0.1";
        ep.port = port;
        ep.passphrase = secret;
        ep.streamId = "#!::r=live/feed1";
        std::string error;
        REQUIRE_MESSAGE(rx.input.open(ep, &error), error);
        rx.start();

        sockaddr_in peer{};
        int peerLen = sizeof(peer);
        const SRTSOCKET conn = srt_accept(lsn, reinterpret_cast<sockaddr*>(&peer), &peerLen);
        REQUIRE(conn != SRT_INVALID_SOCK);
        char sid[513] = {};
        int sidLen = sizeof(sid) - 1;
        srt_getsockflag(conn, SRTO_STREAMID, sid, &sidLen);
        CHECK(std::string(sid, static_cast<std::size_t>(sidLen)) == "#!::r=live/feed1");

        const auto messages = sampleMessages();
        sendAll(conn, messages);
        REQUIRE(waitFor([&] { return rx.get().messages == messages.size(); }, 5s));
        // Stats are refreshed every 250 ms.
        REQUIRE(waitFor([&] { return rx.get().keyState == "secured"; }, 2s));
        const auto s = rx.get();
        CHECK(s.state == SrtConnectionState::Connected);
        CHECK(s.mode == SrtMode::Caller);
        CHECK(s.encrypted);
        CHECK(s.keyLength == 16);
        CHECK(s.connections == 1);
        CHECK(s.packetsUndecrypted == 0);
        CHECK(s.latencyMs == 120);
        srt_close(conn);
        REQUIRE(waitFor([&] { return rx.get().state == SrtConnectionState::Connecting; }, 5s));
        CHECK(rx.get().disconnects == 1);
    }
    SUBCASE("wrong passphrase")
    {
        Receiver rx;
        SrtEndpoint ep;
        ep.host = "127.0.0.1";
        ep.port = port;
        ep.passphrase = "not the right one";
        ep.connectTimeoutMs = 1000;
        std::string error;
        REQUIRE_MESSAGE(rx.input.open(ep, &error), error);
        rx.start();
        REQUIRE(waitFor([&] { return rx.get().failedAttempts >= 1; }, 3s));
        const auto s = rx.get();
        CHECK(s.connections == 0);
        CHECK(s.state == SrtConnectionState::Connecting);
        CHECK_MESSAGE(s.lastError.find("assphrase") != std::string::npos, s.lastError);
    }
    srt_close(lsn);
}

TEST_CASE("SrtInput reports a listener port that is already in use")
{
    SrtInput first;
    SrtEndpoint ep;
    ep.mode = SrtMode::Listener;
    ep.host = "127.0.0.1";
    std::string error;
    REQUIRE_MESSAGE(first.open(ep, &error), error);
    ep.port = first.boundPort();

    SrtInput second;
    CHECK_FALSE(second.open(ep, &error));
    CHECK_MESSAGE(error.find("failed") != std::string::npos, error);
}

TEST_CASE("Session receives SRT as a listener; alarms rise when the caller leaves")
{
    app::Session session;
    SrtEndpoint ep;
    ep.mode = SrtMode::Listener;
    ep.host = "127.0.0.1";
    std::string error;
    REQUIRE_MESSAGE(session.startSrt(ep, {}, &error), error);
    const auto first = session.snapshot();
    REQUIRE(first.srt);
    REQUIRE(first.srt->localPort != 0);
    CHECK(first.srt->state == SrtConnectionState::Listening);
    CHECK(first.source == "srt://127.0.0.1:0?mode=listener");

    const auto messages = sampleMessages();
    {
        RawCaller caller;
        REQUIRE(caller.connect(first.srt->localPort));
        sendAll(caller.s, messages);
        REQUIRE(waitFor([&] { return session.snapshot().srt->messages == messages.size(); }, 5s));
        const auto s = session.snapshot();
        CHECK(s.totalPackets == 2000);
        CHECK(s.programs.size() == 1);
        CHECK(s.srt->state == SrtConnectionState::Connected);
    }
    REQUIRE(waitFor([&] { return session.snapshot().activeAlarms.size() >= 2; }, 3s));
    session.stop();
    CHECK(session.state() == app::SessionState::Stopped);
}

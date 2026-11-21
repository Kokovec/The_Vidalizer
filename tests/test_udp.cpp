#include "app/session.h"
#include "core/analyzer.h"
#include "core/udp_input.h"
#include "ts_builder.h"

#include <doctest/doctest.h>

#include <thread>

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

using namespace vid;
using namespace vid::core;
using namespace std::chrono_literals;

// ---------------------------------------------------------------------------
// URLs
// ---------------------------------------------------------------------------

TEST_CASE("UDP URL parsing")
{
    SUBCASE("multicast with interface")
    {
        const auto ep = parseUdpUrl("udp://239.1.1.1:1234?iface=192.168.1.10");
        REQUIRE(ep);
        CHECK(ep->address == "239.1.1.1");
        CHECK(ep->port == 1234);
        CHECK(ep->source.empty());
        CHECK(ep->interfaceAddress == "192.168.1.10");
        CHECK(ep->encapsulation == Encapsulation::Auto);
    }
    SUBCASE("VLC-style listen and source-specific multicast")
    {
        auto ep = parseUdpUrl("udp://@239.1.1.1:5000");
        REQUIRE(ep);
        CHECK(ep->source.empty());
        CHECK(ep->address == "239.1.1.1");

        ep = parseUdpUrl("rtp://10.0.0.5@232.1.2.3:5004");
        REQUIRE(ep);
        CHECK(ep->source == "10.0.0.5");
        CHECK(ep->address == "232.1.2.3");
        CHECK(ep->encapsulation == Encapsulation::Rtp);
    }
    SUBCASE("unicast on any address, forced encapsulation, buffer size")
    {
        const auto ep = parseUdpUrl("UDP://:1234?encap=udp&buffer=1048576");
        REQUIRE(ep);
        CHECK(ep->address.empty());
        CHECK(ep->encapsulation == Encapsulation::Udp);
        CHECK(ep->receiveBufferBytes == 1048576);
    }
    SUBCASE("errors")
    {
        std::string error;
        CHECK_FALSE(parseUdpUrl("http://1.2.3.4:80", &error));
        CHECK_FALSE(parseUdpUrl("udp://239.1.1.1", &error));
        CHECK(error.find("port") != std::string::npos);
        CHECK_FALSE(parseUdpUrl("udp://239.1.1.1:70000", &error));
        CHECK_FALSE(parseUdpUrl("udp://239.1.1:1234", &error));
        CHECK_FALSE(parseUdpUrl("udp://10.0.0.1@192.168.1.1:1234", &error)); // source needs multicast
        CHECK(error.find("multicast") != std::string::npos);
        CHECK_FALSE(parseUdpUrl("udp://239.1.1.1:1234?bogus=1", &error));
        CHECK_FALSE(parseUdpUrl("udp://239.1.1.1:1234?encap=tcp", &error));
    }
    SUBCASE("round trip")
    {
        for (const char* url : {"udp://239.1.1.1:1234", "rtp://10.0.0.5@232.1.2.3:5004?iface=192.168.1.10",
                                "udp://:1234?encap=udp"}) {
            const auto ep = parseUdpUrl(url);
            REQUIRE(ep);
            CHECK(toUrl(*ep) == url);
        }
    }
    CHECK(isMulticastIpv4("224.0.0.1"));
    CHECK(isMulticastIpv4("239.255.255.255"));
    CHECK_FALSE(isMulticastIpv4("240.0.0.1"));
    CHECK_FALSE(isMulticastIpv4("192.168.1.1"));
    CHECK(looksLikeUdpUrl("rtp://x"));
    CHECK_FALSE(looksLikeUdpUrl("C:/udp/file.ts"));
}

// ---------------------------------------------------------------------------
// RTP
// ---------------------------------------------------------------------------

namespace {

test::Bytes rtpDatagram(std::uint16_t seq, const test::Bytes& payload, std::uint32_t ssrc = 0x11223344)
{
    test::Bytes d{0x80, 33, static_cast<std::uint8_t>(seq >> 8), static_cast<std::uint8_t>(seq), 0, 0, 0, 0,
                  static_cast<std::uint8_t>(ssrc >> 24), static_cast<std::uint8_t>(ssrc >> 16),
                  static_cast<std::uint8_t>(ssrc >> 8), static_cast<std::uint8_t>(ssrc)};
    d.insert(d.end(), payload.begin(), payload.end());
    return d;
}

} // namespace

TEST_CASE("RTP header parsing")
{
    const test::Bytes ts(188 * 7, 0x47);
    auto h = parseRtpHeader(rtpDatagram(65535, ts));
    REQUIRE(h);
    CHECK(h->payloadType == 33);
    CHECK(h->sequence == 65535);
    CHECK(h->ssrc == 0x11223344);
    CHECK(h->headerSize == 12);

    // 2 CSRCs, a 1-word extension and 3 bytes of padding.
    test::Bytes d = rtpDatagram(1, {});
    d[0] = 0x80 | 0x20 | 0x10 | 2;
    d.insert(d.end(), 8, 0x00);                // CSRCs
    d.insert(d.end(), {0xBE, 0xDE, 0x00, 0x01}); // extension header, 1 word
    d.insert(d.end(), 4, 0x00);                // extension data
    d.insert(d.end(), ts.begin(), ts.end());
    d.insert(d.end(), {0x00, 0x00, 0x03});     // padding, last byte = count
    h = parseRtpHeader(d);
    REQUIRE(h);
    CHECK(h->headerSize == 12 + 8 + 4 + 4);
    CHECK(h->paddingSize == 3);

    test::Bytes bad = rtpDatagram(1, ts);
    bad[0] = 0x40; // version 1
    CHECK_FALSE(parseRtpHeader(bad));
    CHECK_FALSE(parseRtpHeader(test::Bytes(8, 0x80)));
}

TEST_CASE("encapsulation detection")
{
    test::Bytes ts(188 * 7, 0x00);
    ts[0] = 0x47;
    CHECK(detectEncapsulation(ts) == Encapsulation::Udp);
    CHECK(detectEncapsulation(rtpDatagram(1, ts)) == Encapsulation::Rtp);
    CHECK(detectEncapsulation(test::Bytes(100, 0x00)) == Encapsulation::Auto);
    CHECK(detectEncapsulation(rtpDatagram(1, test::Bytes(100, 0x00))) == Encapsulation::Auto); // RTP, not TS
}

TEST_CASE("RTP sequence tracking")
{
    using R = RtpSequenceTracker::Result;
    RtpSequenceTracker t;
    CHECK(t.update(65533) == R::First);
    CHECK(t.update(65534) == R::InOrder);
    CHECK(t.update(65535) == R::InOrder);
    CHECK(t.update(0) == R::InOrder); // wraparound
    CHECK(t.update(3) == R::Lost);    // 1 and 2 missing
    CHECK(t.lost == 2);
    CHECK(t.update(2) == R::OutOfOrder); // 2 arrives late
    CHECK(t.lost == 1);
    CHECK(t.outOfOrder == 1);
    CHECK(t.update(3) == R::Duplicate);
    CHECK(t.duplicates == 1);
    CHECK(t.update(4) == R::InOrder);
    CHECK(t.update(30000) == R::Reset);
    CHECK(t.resets == 1);
    CHECK(t.update(30001) == R::InOrder);
    CHECK(t.lost == 1);
}

// ---------------------------------------------------------------------------
// Arrival clock: time passes without data
// ---------------------------------------------------------------------------

TEST_CASE("Analyzer::advance raises timeout alarms when a live input goes quiet")
{
    test::StreamSpec spec;
    spec.programs = {test::defaultProgram()};
    spec.durationMs = 1000;
    const auto packets = test::makeStream(spec);

    AnalyzerOptions o;
    o.clock = ClockSource::Arrival;
    Analyzer a(o);
    std::vector<AlarmEvent> alarms;
    a.setAlarmCallback([&](const AlarmEvent& e) { alarms.push_back(e); });

    a.advance(5s); // before any data: nothing happens
    CHECK(a.now() == Time{0});

    // Feed one tick (40 packets) per 10 ms of arrival time.
    for (std::size_t i = 0; i < packets.size(); i += test::StreamSpec::kPacketsPerTick) {
        const std::vector<test::Packet> tick(packets.begin() + static_cast<std::ptrdiff_t>(i),
                                             packets.begin() + static_cast<std::ptrdiff_t>(i + test::StreamSpec::kPacketsPerTick));
        a.feed(test::flatten(tick), Time{std::chrono::milliseconds(i / 4)});
    }
    CHECK(alarms.empty());
    a.advance(1000ms); // completes the first 1 s bitrate window
    CHECK(a.bitrate() == doctest::Approx(4000.0 * 188 * 8).epsilon(0.02));

    // The input stopped at ~1 s. Time keeps passing.
    for (int ms = 1100; ms <= 7000; ms += 100) a.advance(Time{std::chrono::milliseconds(ms)});
    CHECK(a.now() == Time{7s});
    CHECK(a.bitrate() == 0.0);
    auto raised = [&](Indicator ind) {
        return std::count_if(alarms.begin(), alarms.end(), [&](const AlarmEvent& e) {
            return e.indicator == ind && e.transition == AlarmTransition::Raised;
        });
    };
    CHECK(raised(Indicator::PatError) == 1);
    CHECK(raised(Indicator::PmtError) == 1);
    CHECK(raised(Indicator::PidError) == 2); // both ES PIDs, after the 5 s timeout
    CHECK(raised(Indicator::SdtActualError) == 1); // and the DVB SI stopped too (2 s)
    CHECK(raised(Indicator::EitActualError) == 1);
    CHECK(a.activeAlarms().size() == 6);

    AnalyzerOptions pcr; // advance() is a no-op with the PCR clock
    Analyzer b(pcr);
    b.feed(test::flatten(packets));
    const Time before = b.now();
    b.advance(1h);
    CHECK(b.now() == before);
}

// ---------------------------------------------------------------------------
// Loopback: real sockets on 127.0.0.1
// ---------------------------------------------------------------------------

#ifdef _WIN32
namespace {

class LoopbackSender {
public:
    explicit LoopbackSender(std::uint16_t port)
    {
        s_ = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        to_.sin_family = AF_INET;
        to_.sin_port = htons(port);
        inet_pton(AF_INET, "127.0.0.1", &to_.sin_addr);
    }
    ~LoopbackSender() { closesocket(s_); }
    void send(const test::Bytes& d)
    {
        sendto(s_, reinterpret_cast<const char*>(d.data()), static_cast<int>(d.size()), 0,
               reinterpret_cast<const sockaddr*>(&to_), sizeof(to_));
    }

private:
    SOCKET s_;
    sockaddr_in to_{};
};

std::vector<test::Bytes> toDatagrams(const std::vector<test::Packet>& packets, std::size_t perDatagram = 7)
{
    std::vector<test::Bytes> out;
    for (std::size_t i = 0; i < packets.size(); i += perDatagram) {
        const auto end = std::min(packets.size(), i + perDatagram);
        out.push_back(test::flatten({packets.begin() + static_cast<std::ptrdiff_t>(i),
                                     packets.begin() + static_cast<std::ptrdiff_t>(end)}));
    }
    return out;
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

std::vector<test::Packet> sampleStream()
{
    test::StreamSpec spec;
    spec.programs = {test::defaultProgram()};
    spec.durationMs = 2000;
    return test::makeStream(spec);
}

} // namespace

TEST_CASE("UdpInput receives RTP over loopback and counts a lost packet")
{
    UdpEndpoint ep;
    ep.address = "127.0.0.1";
    ep.port = 0; // any free port
    UdpInput input;
    std::string error;
    REQUIRE_MESSAGE(input.open(ep, &error), error);
    REQUIRE(input.boundPort() != 0);

    AnalyzerOptions o;
    o.clock = ClockSource::Arrival;
    Analyzer analyzer(o);
    std::mutex m;
    UdpStats last;
    std::atomic<bool> stop{false};
    std::thread worker([&] {
        input.run(
            [&](std::span<const std::uint8_t> ts, Time t, const UdpStats& s) {
                std::lock_guard lock(m);
                analyzer.feed(ts, t);
                last = s;
            },
            [&](Time, const UdpStats&) {}, stop);
    });

    // Datagram 114 holds packets 798-804: the PAT, PMT, video and audio packets at 200 ms.
    constexpr std::size_t kDropped = 114;
    const auto datagrams = toDatagrams(sampleStream());
    LoopbackSender sender(input.boundPort());
    for (std::size_t i = 0; i < datagrams.size(); ++i)
        if (i != kDropped) sender.send(rtpDatagram(static_cast<std::uint16_t>(i), datagrams[i]));
    const bool got = waitFor([&] { std::lock_guard l(m); return last.datagrams == datagrams.size() - 1; }, 3s);
    stop = true;
    worker.join();

    REQUIRE(got);
    CHECK(last.detected == Encapsulation::Rtp);
    CHECK(last.rtpPackets == datagrams.size() - 1);
    CHECK(last.rtpLost == 1);
    CHECK(last.rtpPayloadType == std::uint8_t{33});
    CHECK(last.rtpSsrc == std::uint32_t{0x11223344});
    CHECK(last.tsBytes == (8000 - 7) * 188);
    CHECK(last.nonTsDatagrams == 0);
    CHECK(last.sender.starts_with("127.0.0.1:"));
    CHECK(analyzer.programs().size() == 1);
    CHECK(analyzer.totalPackets() == 8000 - 7);
    CHECK(analyzer.indicator(Indicator::ContinuityCountError).count == 4); // PAT, PMT, video, audio
}

TEST_CASE("Session receives plain UDP; alarms rise when the sender stops")
{
    app::Session session;
    UdpEndpoint ep;
    ep.address = "127.0.0.1";
    std::string error;
    REQUIRE_MESSAGE(session.startUdp(ep, {}, &error), error);
    const auto first = session.snapshot();
    REQUIRE(first.network);
    REQUIRE(first.network->localPort != 0);
    CHECK(first.source == "udp://127.0.0.1:0");

    const auto datagrams = toDatagrams(sampleStream());
    LoopbackSender sender(first.network->localPort);
    for (const auto& d : datagrams) sender.send(d);
    REQUIRE(waitFor([&] { return session.snapshot().network->datagrams == datagrams.size(); }, 3s));

    auto s = session.snapshot();
    CHECK(s.network->detected == Encapsulation::Udp);
    CHECK(s.totalPackets == 8000);
    CHECK(s.programs.size() == 1);
    CHECK(s.indicators[static_cast<std::size_t>(Indicator::ContinuityCountError)].count == 0);

    // Nothing more arrives: within about 0.5 s the PAT and PMT alarms are raised. (The
    // stream was sent in a burst, so by arrival time its SI also looks repeated too
    // fast: wait for the PAT alarm itself.)
    REQUIRE(waitFor([&] {
        const auto active = session.snapshot().activeAlarms;
        return std::any_of(active.begin(), active.end(), [](const ActiveAlarm& a) { return a.indicator == Indicator::PatError; });
    }, 2s));
    std::vector<AlarmEvent> alarms;
    session.drainAlarms(alarms);
    CHECK(std::any_of(alarms.begin(), alarms.end(), [](const AlarmEvent& e) { return e.indicator == Indicator::PatError; }));

    session.stop();
    CHECK(session.state() == app::SessionState::Stopped);
}

TEST_CASE("UdpInput reports a port that is already in use")
{
    UdpEndpoint ep;
    ep.address = "127.0.0.1";
    UdpInput a;
    REQUIRE(a.open(ep));
    ep.port = a.boundPort();
    UdpInput b;
    std::string error;
    CHECK_FALSE(b.open(ep, &error));
    CHECK(error.find("bind()") != std::string::npos);
}
#endif

#pragma once
// UDP / RTP input (IPv4): unicast and multicast, including source-specific
// multicast, on a chosen network interface.

#include "core/types.h"

#include <atomic>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace vid::core {

enum class Encapsulation : std::uint8_t {
    Auto, // decide from the first datagrams
    Udp,  // TS packets directly in UDP
    Rtp,  // TS in RTP (RFC 2250 / SMPTE 2022-2)
};
const char* encapsulationName(Encapsulation e);

struct UdpEndpoint {
    std::string address;          // multicast group, or local unicast address to bind; empty = any
    std::uint16_t port = 0;       // 0 = let the system choose (tests)
    std::string source;           // source-specific multicast sender; empty = any source
    std::string interfaceAddress; // local IPv4 address of the NIC to use; empty = system default
    Encapsulation encapsulation = Encapsulation::Auto;
    int receiveBufferBytes = 8 * 1024 * 1024;
};

// Parses "udp://[source@]address:port[?iface=a.b.c.d&encap=auto|udp|rtp&buffer=bytes]".
// "rtp://" forces RTP; "udp://" auto-detects unless encap= says otherwise. A leading
// "@" with no source (VLC style, "udp://@239.1.1.1:1234") is accepted.
std::optional<UdpEndpoint> parseUdpUrl(std::string_view url, std::string* error = nullptr);
std::string toUrl(const UdpEndpoint& endpoint);
bool looksLikeUdpUrl(std::string_view text);
bool isValidIpv4(std::string_view text);
bool isMulticastIpv4(std::string_view text);

struct RtpHeader {
    std::uint8_t payloadType = 0;
    bool marker = false;
    std::uint16_t sequence = 0;
    std::uint32_t timestamp = 0;
    std::uint32_t ssrc = 0;
    std::size_t headerSize = 0;  // fixed header + CSRCs + extension
    std::size_t paddingSize = 0; // trailing padding bytes
};
std::optional<RtpHeader> parseRtpHeader(std::span<const std::uint8_t> datagram);

// Udp or Rtp if the datagram clearly carries TS one way or the other, else Auto.
Encapsulation detectEncapsulation(std::span<const std::uint8_t> datagram);

// RTP sequence-number bookkeeping (RFC 3550 style, with wraparound).
class RtpSequenceTracker {
public:
    enum class Result { First, InOrder, Lost, Duplicate, OutOfOrder, Reset };
    static constexpr int kMaxJump = 3000; // larger jumps are treated as a sender restart

    Result update(std::uint16_t sequence);

    std::uint64_t lost = 0;       // net packets missing (late arrivals are subtracted)
    std::uint64_t duplicates = 0;
    std::uint64_t outOfOrder = 0;
    std::uint64_t resets = 0;

private:
    std::optional<std::uint16_t> last_;
};

struct UdpStats {
    std::uint16_t localPort = 0;
    std::string sender; // "ip:port" of the latest datagram
    Encapsulation detected = Encapsulation::Auto;
    std::uint64_t datagrams = 0;
    std::uint64_t bytes = 0;   // UDP payload bytes
    std::uint64_t tsBytes = 0; // after removing RTP headers
    std::size_t tsPacketsPerDatagram = 0; // in the latest datagram
    std::uint64_t nonTsDatagrams = 0;     // payload not starting with 0x47 or not whole packets

    std::uint64_t rtpPackets = 0;
    std::uint64_t rtpInvalid = 0;
    std::uint64_t rtpLost = 0;
    std::uint64_t rtpDuplicates = 0;
    std::uint64_t rtpOutOfOrder = 0;
    std::uint64_t rtpResets = 0;
    std::optional<std::uint8_t> rtpPayloadType;
    std::optional<std::uint32_t> rtpSsrc;
    std::uint64_t rtpSsrcChanges = 0;

    Time lastArrival{0};
    Time maxGap{0};       // largest gap between datagrams since the start
    Time maxGapRecent{0}; // largest gap in the last complete 1 s window
};

struct NetworkInterface {
    std::string name;    // friendly name, e.g. "Ethernet"
    std::string address; // IPv4
};
// IPv4 addresses of network interfaces that are up (loopback included).
std::vector<NetworkInterface> listIpv4Interfaces();

class UdpInput {
public:
    // `ts` is the TS payload of one datagram (RTP header removed).
    using DatagramSink = std::function<void(std::span<const std::uint8_t> ts, Time arrival, const UdpStats& stats)>;
    // Called about every 100 ms while nothing arrives.
    using IdleSink = std::function<void(Time now, const UdpStats& stats)>;

    UdpInput();
    ~UdpInput();
    UdpInput(const UdpInput&) = delete;
    UdpInput& operator=(const UdpInput&) = delete;

    // Creates the socket, binds and joins the group. Errors are logged and returned.
    bool open(const UdpEndpoint& endpoint, std::string* error = nullptr);
    void close();

    // Receives until `stop` is set or a socket error occurs. Times are relative to
    // the start of run().
    void run(const DatagramSink& onDatagram, const IdleSink& onIdle, const std::atomic<bool>& stop);

    const UdpEndpoint& endpoint() const;
    std::uint16_t boundPort() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace vid::core

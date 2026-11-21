#include "core/udp_input.h"

#include "core/log.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <windows.h>
#else
#include <arpa/inet.h>
#include <cerrno>
#include <cstring>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <cctype>
#include <charconv>
#include <chrono>
#include <format>

namespace vid::core {

using namespace std::chrono_literals;

// ---------------------------------------------------------------------------
// Platform glue
// ---------------------------------------------------------------------------

namespace {

#ifdef _WIN32
using SocketHandle = SOCKET;
constexpr SocketHandle kNoSocket = INVALID_SOCKET;
int lastSocketError() { return WSAGetLastError(); }
void closeSocket(SocketHandle s) { closesocket(s); }

std::string socketErrorText(int code)
{
    char* msg = nullptr;
    FormatMessageA(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr,
                   static_cast<DWORD>(code), 0, reinterpret_cast<LPSTR>(&msg), 0, nullptr);
    std::string text = msg ? msg : "unknown error";
    if (msg) LocalFree(msg);
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r' || text.back() == '.')) text.pop_back();
    return std::format("{} (error {})", text, code);
}

// Winsock must be initialised once per process before any socket call.
struct WinsockInit {
    bool ok = false;
    WinsockInit()
    {
        WSADATA data;
        ok = WSAStartup(MAKEWORD(2, 2), &data) == 0;
    }
    ~WinsockInit()
    {
        if (ok) WSACleanup();
    }
};
bool ensureWinsock()
{
    static WinsockInit init;
    return init.ok;
}
bool isTimeout(int e) { return e == WSAETIMEDOUT || e == WSAEWOULDBLOCK || e == WSAEINTR; }
bool isIgnorable(int e) { return e == WSAECONNRESET || e == WSAEMSGSIZE; } // ICMP unreachable / truncated
#else
using SocketHandle = int;
constexpr SocketHandle kNoSocket = -1;
int lastSocketError() { return errno; }
void closeSocket(SocketHandle s) { ::close(s); }
std::string socketErrorText(int code) { return std::format("{} (errno {})", std::strerror(code), code); }
bool ensureWinsock() { return true; }
bool isTimeout(int e) { return e == EAGAIN || e == EWOULDBLOCK || e == EINTR; }
bool isIgnorable(int e) { return e == ECONNREFUSED; }
#endif

in_addr toInAddr(const std::string& ipv4)
{
    in_addr a{};
    if (ipv4.empty())
        a.s_addr = htonl(INADDR_ANY);
    else
        inet_pton(AF_INET, ipv4.c_str(), &a);
    return a;
}

std::string toString(const sockaddr_in& sa)
{
    char buf[INET_ADDRSTRLEN] = {};
    inet_ntop(AF_INET, &sa.sin_addr, buf, sizeof(buf));
    return std::format("{}:{}", buf, ntohs(sa.sin_port));
}

bool equalCaseless(std::string_view a, std::string_view b)
{
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) {
               return std::tolower(static_cast<unsigned char>(x)) == std::tolower(static_cast<unsigned char>(y));
           });
}

bool startsWithCaseless(std::string_view s, std::string_view prefix)
{
    return s.size() >= prefix.size() && equalCaseless(s.substr(0, prefix.size()), prefix);
}

} // namespace

// ---------------------------------------------------------------------------
// Addresses and URLs
// ---------------------------------------------------------------------------

const char* encapsulationName(Encapsulation e)
{
    switch (e) {
    case Encapsulation::Auto: return "auto";
    case Encapsulation::Udp: return "UDP";
    case Encapsulation::Rtp: return "RTP";
    }
    return "?";
}

bool isValidIpv4(std::string_view s)
{
    int parts = 0;
    while (true) {
        unsigned value = 0;
        const auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), value);
        const auto len = static_cast<std::size_t>(p - s.data());
        if (ec != std::errc{} || len == 0 || len > 3 || value > 255) return false;
        ++parts;
        s.remove_prefix(len);
        if (s.empty()) return parts == 4;
        if (s.front() != '.' || parts == 4) return false;
        s.remove_prefix(1);
    }
}

bool isMulticastIpv4(std::string_view s)
{
    if (!isValidIpv4(s)) return false;
    unsigned first = 0;
    std::from_chars(s.data(), s.data() + s.size(), first);
    return first >= 224 && first <= 239;
}

bool looksLikeUdpUrl(std::string_view text)
{
    return startsWithCaseless(text, "udp://") || startsWithCaseless(text, "rtp://");
}

std::optional<UdpEndpoint> parseUdpUrl(std::string_view url, std::string* error)
{
    auto fail = [&](std::string msg) -> std::optional<UdpEndpoint> {
        if (error) *error = std::move(msg);
        return std::nullopt;
    };

    UdpEndpoint ep;
    if (startsWithCaseless(url, "udp://")) {
        ep.encapsulation = Encapsulation::Auto;
    } else if (startsWithCaseless(url, "rtp://")) {
        ep.encapsulation = Encapsulation::Rtp;
    } else {
        return fail("URL must start with udp:// or rtp://");
    }
    url.remove_prefix(6);

    std::string_view query;
    if (const auto q = url.find('?'); q != std::string_view::npos) {
        query = url.substr(q + 1);
        url = url.substr(0, q);
    }
    if (const auto at = url.find('@'); at != std::string_view::npos) {
        ep.source = std::string(url.substr(0, at));
        url.remove_prefix(at + 1);
    }

    const auto colon = url.rfind(':');
    if (colon == std::string_view::npos) return fail("missing :port");
    ep.address = std::string(url.substr(0, colon));
    const std::string_view portText = url.substr(colon + 1);
    unsigned port = 0;
    const auto [p, ec] = std::from_chars(portText.data(), portText.data() + portText.size(), port);
    if (ec != std::errc{} || p != portText.data() + portText.size() || port > 65535)
        return fail(std::format("invalid port '{}'", portText));
    ep.port = static_cast<std::uint16_t>(port);

    while (!query.empty()) {
        const auto amp = query.find('&');
        const std::string_view item = query.substr(0, amp);
        query = amp == std::string_view::npos ? std::string_view{} : query.substr(amp + 1);
        const auto eq = item.find('=');
        const std::string_view key = item.substr(0, eq);
        const std::string_view value = eq == std::string_view::npos ? std::string_view{} : item.substr(eq + 1);
        if (equalCaseless(key, "iface") || equalCaseless(key, "localaddr")) {
            ep.interfaceAddress = std::string(value);
        } else if (equalCaseless(key, "encap")) {
            if (equalCaseless(value, "auto"))
                ep.encapsulation = Encapsulation::Auto;
            else if (equalCaseless(value, "udp"))
                ep.encapsulation = Encapsulation::Udp;
            else if (equalCaseless(value, "rtp"))
                ep.encapsulation = Encapsulation::Rtp;
            else
                return fail(std::format("unknown encap '{}' (auto, udp or rtp)", value));
        } else if (equalCaseless(key, "buffer")) {
            int bytes = 0;
            const auto [bp, bec] = std::from_chars(value.data(), value.data() + value.size(), bytes);
            if (bec != std::errc{} || bytes <= 0) return fail(std::format("invalid buffer '{}'", value));
            ep.receiveBufferBytes = bytes;
        } else if (!key.empty()) {
            return fail(std::format("unknown option '{}'", key));
        }
    }

    if (!ep.address.empty() && !isValidIpv4(ep.address))
        return fail(std::format("'{}' is not an IPv4 address", ep.address));
    if (!ep.source.empty() && !isValidIpv4(ep.source))
        return fail(std::format("source '{}' is not an IPv4 address", ep.source));
    if (!ep.source.empty() && !isMulticastIpv4(ep.address))
        return fail("a source address (source@group) needs a multicast group");
    if (!ep.interfaceAddress.empty() && !isValidIpv4(ep.interfaceAddress))
        return fail(std::format("interface '{}' is not an IPv4 address", ep.interfaceAddress));
    return ep;
}

std::string toUrl(const UdpEndpoint& ep)
{
    std::string url = ep.encapsulation == Encapsulation::Rtp ? "rtp://" : "udp://";
    if (!ep.source.empty()) url += ep.source + "@";
    url += std::format("{}:{}", ep.address, ep.port);
    std::string query;
    auto add = [&](std::string item) { query += (query.empty() ? "?" : "&") + item; };
    if (!ep.interfaceAddress.empty()) add("iface=" + ep.interfaceAddress);
    if (ep.encapsulation == Encapsulation::Udp) add("encap=udp");
    return url + query;
}

// ---------------------------------------------------------------------------
// RTP
// ---------------------------------------------------------------------------

std::optional<RtpHeader> parseRtpHeader(std::span<const std::uint8_t> d)
{
    if (d.size() < 12 || (d[0] >> 6) != 2) return std::nullopt;
    RtpHeader h;
    const bool padding = (d[0] & 0x20) != 0;
    const bool extension = (d[0] & 0x10) != 0;
    const std::size_t csrcCount = d[0] & 0x0F;
    h.marker = (d[1] & 0x80) != 0;
    h.payloadType = d[1] & 0x7F;
    h.sequence = static_cast<std::uint16_t>((d[2] << 8) | d[3]);
    h.timestamp = (std::uint32_t{d[4]} << 24) | (std::uint32_t{d[5]} << 16) | (std::uint32_t{d[6]} << 8) | d[7];
    h.ssrc = (std::uint32_t{d[8]} << 24) | (std::uint32_t{d[9]} << 16) | (std::uint32_t{d[10]} << 8) | d[11];

    std::size_t size = 12 + 4 * csrcCount;
    if (extension) {
        if (d.size() < size + 4) return std::nullopt;
        const std::size_t words = (std::size_t{d[size + 2]} << 8) | d[size + 3];
        size += 4 + 4 * words;
    }
    if (d.size() < size) return std::nullopt;
    if (padding) {
        h.paddingSize = d.back();
        if (h.paddingSize == 0 || size + h.paddingSize > d.size()) return std::nullopt;
    }
    h.headerSize = size;
    return h;
}

Encapsulation detectEncapsulation(std::span<const std::uint8_t> d)
{
    if (!d.empty() && d[0] == kSyncByte && (d.size() % 188 == 0 || d.size() % 204 == 0)) return Encapsulation::Udp;
    if (const auto h = parseRtpHeader(d)) {
        const std::size_t payload = d.size() - h->headerSize - h->paddingSize;
        if (payload > 0 && d[h->headerSize] == kSyncByte) return Encapsulation::Rtp;
    }
    return Encapsulation::Auto;
}

RtpSequenceTracker::Result RtpSequenceTracker::update(std::uint16_t seq)
{
    if (!last_) {
        last_ = seq;
        return Result::First;
    }
    const auto diff = static_cast<std::int16_t>(static_cast<std::uint16_t>(seq - *last_ - 1)); // 0 = in order
    if (diff == 0) {
        last_ = seq;
        return Result::InOrder;
    }
    if (diff > 0 && diff < kMaxJump) {
        lost += static_cast<std::uint64_t>(diff);
        last_ = seq;
        return Result::Lost;
    }
    if (diff == -1) { // same sequence number again
        ++duplicates;
        return Result::Duplicate;
    }
    if (diff < 0 && diff > -kMaxJump) { // a late packet, already counted as lost
        ++outOfOrder;
        if (lost > 0) --lost;
        return Result::OutOfOrder;
    }
    ++resets;
    last_ = seq;
    return Result::Reset;
}

// ---------------------------------------------------------------------------
// Interfaces
// ---------------------------------------------------------------------------

std::vector<NetworkInterface> listIpv4Interfaces()
{
    std::vector<NetworkInterface> out;
#ifdef _WIN32
    ULONG size = 16 * 1024;
    std::vector<unsigned char> buffer;
    ULONG rc = ERROR_BUFFER_OVERFLOW;
    for (int attempt = 0; attempt < 3 && rc == ERROR_BUFFER_OVERFLOW; ++attempt) {
        buffer.resize(size);
        rc = GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
                                  nullptr, reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data()), &size);
    }
    if (rc != NO_ERROR) {
        coreLog()->warn("Could not list network interfaces (error {})", rc);
        return out;
    }
    for (auto* a = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buffer.data()); a; a = a->Next) {
        if (a->OperStatus != IfOperStatusUp) continue;
        char name[256] = {};
        WideCharToMultiByte(CP_UTF8, 0, a->FriendlyName, -1, name, sizeof(name), nullptr, nullptr);
        for (auto* u = a->FirstUnicastAddress; u; u = u->Next) {
            if (u->Address.lpSockaddr->sa_family != AF_INET) continue;
            char ip[INET_ADDRSTRLEN] = {};
            inet_ntop(AF_INET, &reinterpret_cast<sockaddr_in*>(u->Address.lpSockaddr)->sin_addr, ip, sizeof(ip));
            out.push_back({name, ip});
        }
    }
#else
    ifaddrs* list = nullptr;
    if (getifaddrs(&list) != 0) return out;
    for (ifaddrs* i = list; i; i = i->ifa_next) {
        if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET || !(i->ifa_flags & IFF_UP)) continue;
        char ip[INET_ADDRSTRLEN] = {};
        inet_ntop(AF_INET, &reinterpret_cast<sockaddr_in*>(i->ifa_addr)->sin_addr, ip, sizeof(ip));
        out.push_back({i->ifa_name, ip});
    }
    freeifaddrs(list);
#endif
    return out;
}

// ---------------------------------------------------------------------------
// UdpInput
// ---------------------------------------------------------------------------

struct UdpInput::Impl {
    UdpEndpoint endpoint;
    SocketHandle socket = kNoSocket;
    std::uint16_t boundPort = 0;
};

UdpInput::UdpInput() : impl_(std::make_unique<Impl>()) {}
UdpInput::~UdpInput() { close(); }

const UdpEndpoint& UdpInput::endpoint() const { return impl_->endpoint; }
std::uint16_t UdpInput::boundPort() const { return impl_->boundPort; }

void UdpInput::close()
{
    if (impl_->socket != kNoSocket) {
        closeSocket(impl_->socket); // also leaves any joined group
        impl_->socket = kNoSocket;
    }
}

bool UdpInput::open(const UdpEndpoint& ep, std::string* error)
{
    close();
    impl_->endpoint = ep;
    const std::string url = toUrl(ep);
    auto fail = [&](const std::string& what) {
        const std::string msg = std::format("{}: {}", url, what);
        coreLog()->error("Cannot open {}", msg);
        if (error) *error = msg;
        close();
        return false;
    };
    auto fromLastError = [&](const char* step) { return fail(std::format("{} failed: {}", step, socketErrorText(lastSocketError()))); };

    if (!ensureWinsock()) return fail("Winsock initialisation failed");
    const bool multicast = isMulticastIpv4(ep.address);

    impl_->socket = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (impl_->socket == kNoSocket) return fromLastError("socket()");
    SocketHandle s = impl_->socket;

    if (multicast) { // let other receivers (another analyzer, a player) share the group
        const int on = 1;
        setsockopt(s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&on), sizeof(on));
    }
    const int rcvbuf = ep.receiveBufferBytes;
    setsockopt(s, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<const char*>(&rcvbuf), sizeof(rcvbuf));

    // Receive timeout, so run() can notice stop requests and report idle time.
#ifdef _WIN32
    const DWORD timeoutMs = 100;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeoutMs), sizeof(timeoutMs));
#else
    timeval tv{0, 100000};
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
#endif

    // Windows can't bind to a group address: bind to the interface (or any) and join.
    // POSIX binds to the group so unrelated traffic on the port is filtered out.
    sockaddr_in local{};
    local.sin_family = AF_INET;
    local.sin_port = htons(ep.port);
#ifdef _WIN32
    local.sin_addr = toInAddr(multicast ? ep.interfaceAddress : (ep.address.empty() ? ep.interfaceAddress : ep.address));
#else
    local.sin_addr = toInAddr(multicast ? ep.address : (ep.address.empty() ? ep.interfaceAddress : ep.address));
#endif
    if (::bind(s, reinterpret_cast<const sockaddr*>(&local), sizeof(local)) != 0) return fromLastError("bind()");

    if (multicast) {
        if (!ep.source.empty()) {
            ip_mreq_source mreq{};
            mreq.imr_multiaddr = toInAddr(ep.address);
            mreq.imr_sourceaddr = toInAddr(ep.source);
            mreq.imr_interface = toInAddr(ep.interfaceAddress);
            if (setsockopt(s, IPPROTO_IP, IP_ADD_SOURCE_MEMBERSHIP, reinterpret_cast<const char*>(&mreq), sizeof(mreq)) != 0)
                return fromLastError("source-specific join (IP_ADD_SOURCE_MEMBERSHIP)");
        } else {
            ip_mreq mreq{};
            mreq.imr_multiaddr = toInAddr(ep.address);
            mreq.imr_interface = toInAddr(ep.interfaceAddress);
            if (setsockopt(s, IPPROTO_IP, IP_ADD_MEMBERSHIP, reinterpret_cast<const char*>(&mreq), sizeof(mreq)) != 0)
                return fromLastError("multicast join (IP_ADD_MEMBERSHIP)");
        }
    }

    sockaddr_in bound{};
    socklen_t boundLen = sizeof(bound);
    getsockname(s, reinterpret_cast<sockaddr*>(&bound), &boundLen);
    impl_->boundPort = ntohs(bound.sin_port);

    int actualBuf = 0;
    socklen_t bufLen = sizeof(actualBuf);
    getsockopt(s, SOL_SOCKET, SO_RCVBUF, reinterpret_cast<char*>(&actualBuf), &bufLen);

    const std::string iface = ep.interfaceAddress.empty() ? "default interface" : "interface " + ep.interfaceAddress;
    if (multicast)
        coreLog()->info("Joined {}{} on {}, port {} (receive buffer {} KB)",
                        ep.source.empty() ? "" : ep.source + " -> ", ep.address, iface, impl_->boundPort, actualBuf / 1024);
    else
        coreLog()->info("Listening for unicast on {}:{} (receive buffer {} KB)",
                        ep.address.empty() ? (ep.interfaceAddress.empty() ? "0.0.0.0" : ep.interfaceAddress) : ep.address,
                        impl_->boundPort, actualBuf / 1024);
    return true;
}

void UdpInput::run(const DatagramSink& onDatagram, const IdleSink& onIdle, const std::atomic<bool>& stop)
{
    const SocketHandle s = impl_->socket;
    if (s == kNoSocket) return;

    using Clock = std::chrono::steady_clock;
    const auto start = Clock::now();
    auto elapsed = [&] { return std::chrono::duration_cast<Time>(Clock::now() - start); };

    UdpStats stats;
    stats.localPort = impl_->boundPort;
    Encapsulation encap = impl_->endpoint.encapsulation;
    stats.detected = encap;
    RtpSequenceTracker sequence;
    std::vector<std::uint8_t> buffer(65536);
    sockaddr_in lastFrom{};
    Time gapWindowStart{0};
    Time gapWindowMax{0};

    while (!stop.load(std::memory_order_relaxed)) {
        sockaddr_in from{};
        socklen_t fromLen = sizeof(from);
        const auto n = ::recvfrom(s, reinterpret_cast<char*>(buffer.data()), static_cast<int>(buffer.size()), 0,
                                  reinterpret_cast<sockaddr*>(&from), &fromLen);
        const Time now = elapsed();
        if (now - gapWindowStart >= 1s) {
            stats.maxGapRecent = gapWindowMax;
            gapWindowMax = Time{0};
            gapWindowStart = now;
        }

        if (n < 0) {
            const int err = lastSocketError();
            if (isTimeout(err)) {
                if (stats.datagrams > 0) gapWindowMax = std::max(gapWindowMax, now - stats.lastArrival);
                onIdle(now, stats);
                continue;
            }
            if (isIgnorable(err)) continue;
            coreLog()->error("Receive failed on {}: {}", toUrl(impl_->endpoint), socketErrorText(err));
            break;
        }

        if (stats.datagrams > 0) {
            const Time gap = now - stats.lastArrival;
            gapWindowMax = std::max(gapWindowMax, gap);
            stats.maxGap = std::max(stats.maxGap, gap);
        }
        stats.lastArrival = now;
        ++stats.datagrams;
        stats.bytes += static_cast<std::uint64_t>(n);
        if (from.sin_addr.s_addr != lastFrom.sin_addr.s_addr || from.sin_port != lastFrom.sin_port) {
            if (stats.datagrams > 1) coreLog()->info("Sender changed: {} -> {}", stats.sender, toString(from));
            stats.sender = toString(from);
            lastFrom = from;
        }

        std::span<const std::uint8_t> d(buffer.data(), static_cast<std::size_t>(n));
        if (encap == Encapsulation::Auto) {
            encap = detectEncapsulation(d);
            if (encap == Encapsulation::Auto) {
                ++stats.nonTsDatagrams;
                continue;
            }
            stats.detected = encap;
            coreLog()->info("Detected {} encapsulation from {}", encapsulationName(encap), stats.sender);
        }

        if (encap == Encapsulation::Rtp) {
            const auto h = parseRtpHeader(d);
            if (!h) {
                ++stats.rtpInvalid;
                continue;
            }
            ++stats.rtpPackets;
            if (stats.rtpSsrc && *stats.rtpSsrc != h->ssrc) {
                ++stats.rtpSsrcChanges;
                coreLog()->info("RTP SSRC changed: {:#010x} -> {:#010x}", *stats.rtpSsrc, h->ssrc);
            }
            stats.rtpSsrc = h->ssrc;
            stats.rtpPayloadType = h->payloadType;
            const auto result = sequence.update(h->sequence);
            if (result == RtpSequenceTracker::Result::Reset)
                coreLog()->info("RTP sequence jumped to {}; treating as a sender restart", h->sequence);
            stats.rtpLost = sequence.lost;
            stats.rtpDuplicates = sequence.duplicates;
            stats.rtpOutOfOrder = sequence.outOfOrder;
            stats.rtpResets = sequence.resets;
            d = d.subspan(h->headerSize, d.size() - h->headerSize - h->paddingSize);
        }
        if (d.empty()) continue;
        if (d[0] != kSyncByte || d.size() % kTsPacketSize != 0) ++stats.nonTsDatagrams;
        stats.tsPacketsPerDatagram = d.size() / kTsPacketSize;
        stats.tsBytes += d.size();
        onDatagram(d, now, stats);
    }
}

} // namespace vid::core

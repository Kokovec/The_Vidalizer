#include "core/srt_input.h"

#include "core/log.h"
#include "core/udp_input.h" // isValidIpv4

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#endif

#include <access_control.h>
#include <srt.h>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <chrono>
#include <format>
#include <thread>

namespace vid::core {

using namespace std::chrono_literals;

namespace {

constexpr int kMaxMessage = 1500;     // live-mode payloads are at most 1456 bytes
constexpr Time kRetryDelay = 1s;      // caller: wait between connection attempts
constexpr Time kStatsInterval = 250ms;
constexpr int kWaitMs = 100;

// ---------------------------------------------------------------------------
// libsrt setup: started once per process, its log routed to the core logger.
// ---------------------------------------------------------------------------

void srtLogHandler(void*, int level, const char*, int, const char* area, const char* message)
{
    std::string_view msg = message ? message : "";
    while (!msg.empty() && (msg.back() == '\n' || msg.back() == '\r')) msg.remove_suffix(1);
    // libsrt's own errors mostly repeat what this file reports with more context,
    // so keep them at debug unless they're critical.
    if (level <= LOG_CRIT)
        coreLog()->error("libsrt: {}", msg);
    else
        coreLog()->debug("libsrt [{}]: {}", area ? area : "", msg);
}

struct SrtLibrary {
    bool ok = false;
    SrtLibrary()
    {
        ok = srt_startup() >= 0;
        srt_setloglevel(LOG_WARNING);
        srt_setlogflags(SRT_LOGF_DISABLE_TIME | SRT_LOGF_DISABLE_THREADNAME | SRT_LOGF_DISABLE_SEVERITY |
                        SRT_LOGF_DISABLE_EOL);
        srt_setloghandler(nullptr, &srtLogHandler);
    }
    ~SrtLibrary()
    {
        srt_setloghandler(nullptr, nullptr);
        if (ok) srt_cleanup();
    }
};
// srt_startup()/srt_cleanup() don't nest reliably, so start once and clean up at exit.
bool ensureSrt()
{
    static SrtLibrary lib;
    return lib.ok;
}

std::string lastSrtError() { return srt_getlasterror_str(); }

// ---------------------------------------------------------------------------
// URL helpers
// ---------------------------------------------------------------------------

bool equalCaseless(std::string_view a, std::string_view b)
{
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) {
               return std::tolower(static_cast<unsigned char>(x)) == std::tolower(static_cast<unsigned char>(y));
           });
}

int hexValue(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

std::optional<std::string> percentDecode(std::string_view s)
{
    std::string out;
    out.reserve(s.size());
    for (std::size_t i = 0; i < s.size(); ++i) {
        if (s[i] != '%') {
            out += s[i];
            continue;
        }
        if (i + 2 >= s.size()) return std::nullopt;
        const int hi = hexValue(s[i + 1]), lo = hexValue(s[i + 2]);
        if (hi < 0 || lo < 0) return std::nullopt;
        out += static_cast<char>(hi * 16 + lo);
        i += 2;
    }
    return out;
}

std::string percentEncode(std::string_view s)
{
    std::string out;
    for (const char c : s) {
        const auto u = static_cast<unsigned char>(c);
        if (std::isalnum(u) || c == '-' || c == '_' || c == '.' || c == '~' || c == '!' || c == ':' || c == ',' ||
            c == '/' || c == '#' || c == '=')
            out += c;
        else
            out += std::format("%{:02X}", u);
    }
    return out;
}

template <typename T>
bool parseNumber(std::string_view text, T& value)
{
    const auto [p, ec] = std::from_chars(text.data(), text.data() + text.size(), value);
    return ec == std::errc{} && p == text.data() + text.size();
}

// ---------------------------------------------------------------------------
// Sockets
// ---------------------------------------------------------------------------

std::string toString(const sockaddr_in& sa)
{
    char buf[INET_ADDRSTRLEN] = {};
    inet_ntop(AF_INET, &sa.sin_addr, buf, sizeof(buf));
    return std::format("{}:{}", buf, ntohs(sa.sin_port));
}

sockaddr_in ipv4Address(const std::string& ip, std::uint16_t port)
{
    sockaddr_in sa{};
    sa.sin_family = AF_INET;
    sa.sin_port = htons(port);
    if (ip.empty())
        sa.sin_addr.s_addr = htonl(INADDR_ANY);
    else
        inet_pton(AF_INET, ip.c_str(), &sa.sin_addr);
    return sa;
}

std::optional<sockaddr_in> resolveIpv4(const std::string& host, std::uint16_t port, std::string* error)
{
    if (isValidIpv4(host)) return ipv4Address(host, port);
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_DGRAM;
    addrinfo* result = nullptr;
    const int rc = getaddrinfo(host.c_str(), nullptr, &hints, &result);
    if (rc != 0 || !result) {
        if (error) *error = std::format("cannot resolve host '{}' (error {})", host, rc);
        return std::nullopt;
    }
    sockaddr_in sa = *reinterpret_cast<const sockaddr_in*>(result->ai_addr);
    sa.sin_port = htons(port);
    freeaddrinfo(result);
    return sa;
}

template <typename T>
bool setFlag(SRTSOCKET s, SRT_SOCKOPT opt, const T& value, const char* name, std::string* error)
{
    if (srt_setsockflag(s, opt, &value, sizeof(value)) == SRT_ERROR) {
        *error = std::format("setting {} failed: {}", name, lastSrtError());
        return false;
    }
    return true;
}

bool setFlag(SRTSOCKET s, SRT_SOCKOPT opt, const std::string& value, const char* name, std::string* error)
{
    if (srt_setsockflag(s, opt, value.data(), static_cast<int>(value.size())) == SRT_ERROR) {
        *error = std::format("setting {} failed: {}", name, lastSrtError());
        return false;
    }
    return true;
}

// Options set before bind/connect. A listener's options are inherited by the
// sockets it accepts.
bool configure(SRTSOCKET s, const SrtEndpoint& ep, std::string* error)
{
    const SRT_TRANSTYPE live = SRTT_LIVE;
    const bool no = false;
    if (!setFlag(s, SRTO_TRANSTYPE, live, "SRTO_TRANSTYPE", error)) return false;
    if (!setFlag(s, SRTO_RCVSYN, no, "SRTO_RCVSYN", error)) return false; // non-blocking; run() uses epoll
    if (!setFlag(s, SRTO_SNDSYN, no, "SRTO_SNDSYN", error)) return false;
    if (!setFlag(s, SRTO_LATENCY, ep.latencyMs, "SRTO_LATENCY", error)) return false;
    if (!setFlag(s, SRTO_CONNTIMEO, ep.connectTimeoutMs, "SRTO_CONNTIMEO", error)) return false;
    if (!ep.passphrase.empty()) {
        if (!setFlag(s, SRTO_PASSPHRASE, ep.passphrase, "SRTO_PASSPHRASE", error)) return false;
        if (ep.keyLength && !setFlag(s, SRTO_PBKEYLEN, ep.keyLength, "SRTO_PBKEYLEN", error)) return false;
    }
    if (ep.mode == SrtMode::Caller && !ep.streamId.empty() &&
        !setFlag(s, SRTO_STREAMID, ep.streamId, "SRTO_STREAMID", error))
        return false;
    return true;
}

std::string keyStateName(int state)
{
    switch (state) {
    case SRT_KM_S_UNSECURED: return "unsecured";
    case SRT_KM_S_SECURING: return "securing";
    case SRT_KM_S_SECURED: return "secured";
    case SRT_KM_S_NOSECRET: return "no secret";
    case SRT_KM_S_BADSECRET: return "bad secret";
    case 5: return "bad crypto mode"; // SRT_KM_S_BADCRYPTOMODE, only declared with the AEAD preview
    }
    return std::format("state {}", state);
}

std::string rejectText(SRTSOCKET s)
{
    const int reason = srt_getrejectreason(s);
    if (reason == SRT_REJX_OVERLOAD) return "rejected: the listener is busy";
    if (reason >= SRT_REJC_PREDEFINED) return std::format("rejected by the peer (code {})", reason);
    return srt_rejectreason_str(reason);
}

} // namespace

// ---------------------------------------------------------------------------
// Names and URLs
// ---------------------------------------------------------------------------

const char* srtModeName(SrtMode m) { return m == SrtMode::Listener ? "listener" : "caller"; }

const char* srtStateName(SrtConnectionState s)
{
    switch (s) {
    case SrtConnectionState::Idle: return "idle";
    case SrtConnectionState::Connecting: return "connecting";
    case SrtConnectionState::Listening: return "listening";
    case SrtConnectionState::Connected: return "connected";
    }
    return "?";
}

bool looksLikeSrtUrl(std::string_view text) { return text.size() >= 6 && equalCaseless(text.substr(0, 6), "srt://"); }

std::optional<SrtEndpoint> parseSrtUrl(std::string_view url, std::string* error)
{
    auto fail = [&](std::string msg) -> std::optional<SrtEndpoint> {
        if (error) *error = std::move(msg);
        return std::nullopt;
    };
    if (!looksLikeSrtUrl(url)) return fail("URL must start with srt://");
    url.remove_prefix(6);

    std::string_view query;
    if (const auto q = url.find('?'); q != std::string_view::npos) {
        query = url.substr(q + 1);
        url = url.substr(0, q);
    }
    if (!url.empty() && url.back() == '/') url.remove_suffix(1);

    SrtEndpoint ep;
    const auto colon = url.rfind(':');
    if (colon == std::string_view::npos) return fail("missing :port");
    ep.host = std::string(url.substr(0, colon));
    if (!ep.host.empty() && ep.host.front() == '@') ep.host.erase(0, 1); // VLC-style "srt://@:9000"
    const std::string_view portText = url.substr(colon + 1);
    unsigned port = 0;
    if (!parseNumber(portText, port) || port > 65535) return fail(std::format("invalid port '{}'", portText));
    ep.port = static_cast<std::uint16_t>(port);

    std::optional<SrtMode> mode;
    while (!query.empty()) {
        const auto amp = query.find('&');
        const std::string_view item = query.substr(0, amp);
        query = amp == std::string_view::npos ? std::string_view{} : query.substr(amp + 1);
        const auto eq = item.find('=');
        const std::string_view key = item.substr(0, eq);
        const auto decoded = percentDecode(eq == std::string_view::npos ? std::string_view{} : item.substr(eq + 1));
        if (!decoded) return fail(std::format("bad percent-encoding in '{}'", key));
        const std::string& value = *decoded;

        if (equalCaseless(key, "mode")) {
            if (equalCaseless(value, "caller") || equalCaseless(value, "client"))
                mode = SrtMode::Caller;
            else if (equalCaseless(value, "listener") || equalCaseless(value, "server"))
                mode = SrtMode::Listener;
            else if (equalCaseless(value, "rendezvous"))
                return fail("rendezvous mode is not supported (use caller or listener)");
            else
                return fail(std::format("unknown mode '{}' (caller or listener)", value));
        } else if (equalCaseless(key, "streamid")) {
            ep.streamId = value;
        } else if (equalCaseless(key, "passphrase")) {
            ep.passphrase = value;
        } else if (equalCaseless(key, "pbkeylen")) {
            if (!parseNumber(std::string_view(value), ep.keyLength) ||
                (ep.keyLength != 0 && ep.keyLength != 16 && ep.keyLength != 24 && ep.keyLength != 32))
                return fail(std::format("invalid pbkeylen '{}' (16, 24 or 32)", value));
        } else if (equalCaseless(key, "latency")) {
            if (!parseNumber(std::string_view(value), ep.latencyMs) || ep.latencyMs < 0)
                return fail(std::format("invalid latency '{}' (milliseconds)", value));
        } else if (equalCaseless(key, "adapter")) {
            ep.adapter = value;
        } else if (equalCaseless(key, "timeout") || equalCaseless(key, "conntimeo")) {
            if (!parseNumber(std::string_view(value), ep.connectTimeoutMs) || ep.connectTimeoutMs <= 0)
                return fail(std::format("invalid timeout '{}' (milliseconds)", value));
        } else if (!key.empty()) {
            return fail(std::format("unknown option '{}'", key));
        }
    }

    ep.mode = mode.value_or(ep.host.empty() ? SrtMode::Listener : SrtMode::Caller);
    if (ep.mode == SrtMode::Caller && ep.host.empty()) return fail("caller mode needs a host to connect to");
    if (ep.mode == SrtMode::Caller && ep.port == 0) return fail("caller mode needs a port");
    if (ep.mode == SrtMode::Listener && !ep.host.empty() && !isValidIpv4(ep.host))
        return fail(std::format("listener address '{}' is not a local IPv4 address", ep.host));
    if (!ep.adapter.empty() && !isValidIpv4(ep.adapter))
        return fail(std::format("adapter '{}' is not an IPv4 address", ep.adapter));
    if (!ep.passphrase.empty() && (ep.passphrase.size() < 10 || ep.passphrase.size() > 79))
        return fail("the passphrase must be 10 to 79 characters");
    if (ep.passphrase.empty() && ep.keyLength) return fail("pbkeylen needs a passphrase");
    if (ep.streamId.size() > 512) return fail("the stream ID is longer than 512 characters");
    return ep;
}

std::string toUrl(const SrtEndpoint& ep, bool withPassphrase)
{
    std::string url = std::format("srt://{}:{}?mode={}", ep.host, ep.port, srtModeName(ep.mode));
    if (!ep.adapter.empty()) url += "&adapter=" + ep.adapter;
    if (!ep.streamId.empty()) url += "&streamid=" + percentEncode(ep.streamId);
    if (ep.latencyMs != SrtEndpoint{}.latencyMs) url += std::format("&latency={}", ep.latencyMs);
    if (!ep.passphrase.empty()) url += "&passphrase=" + (withPassphrase ? percentEncode(ep.passphrase) : "*****");
    if (ep.keyLength) url += std::format("&pbkeylen={}", ep.keyLength);
    if (ep.connectTimeoutMs != SrtEndpoint{}.connectTimeoutMs) url += std::format("&timeout={}", ep.connectTimeoutMs);
    return url;
}

// ---------------------------------------------------------------------------
// SrtInput
// ---------------------------------------------------------------------------

struct SrtInput::Impl {
    SrtEndpoint endpoint;
    std::string url; // for logs (passphrase masked)
    sockaddr_in remote{}; // caller
    SRTSOCKET listener = SRT_INVALID_SOCK;
    std::uint16_t boundPort = 0;

    // Shared with the listen callback, which runs on a libsrt thread.
    std::atomic<bool> busy{false}; // a caller is connected
    std::atomic<std::uint64_t> rejected{0};

    static int onListen(void* opaque, SRTSOCKET ns, int, const sockaddr* peer, const char* streamId)
    {
        auto* self = static_cast<Impl*>(opaque);
        const std::string from = peer && peer->sa_family == AF_INET
                                     ? toString(*reinterpret_cast<const sockaddr_in*>(peer))
                                     : std::string("?");
        if (self->busy.load()) {
            ++self->rejected;
            coreLog()->warn("SRT: rejected caller {} (already connected to another caller)", from);
            srt_setrejectreason(ns, SRT_REJX_OVERLOAD);
            return -1;
        }
        coreLog()->debug("SRT: incoming caller {}{}", from,
                         streamId && *streamId ? std::format(", stream ID '{}'", streamId) : std::string());
        return 0;
    }
};

SrtInput::SrtInput() : impl_(std::make_unique<Impl>()) {}
SrtInput::~SrtInput() { close(); }

const SrtEndpoint& SrtInput::endpoint() const { return impl_->endpoint; }
std::uint16_t SrtInput::boundPort() const { return impl_->boundPort; }

void SrtInput::close()
{
    if (impl_->listener != SRT_INVALID_SOCK) {
        srt_close(impl_->listener);
        impl_->listener = SRT_INVALID_SOCK;
    }
}

bool SrtInput::open(const SrtEndpoint& ep, std::string* error)
{
    close();
    impl_->endpoint = ep;
    impl_->url = toUrl(ep);
    impl_->busy = false;
    impl_->rejected = 0;
    auto fail = [&](const std::string& what) {
        const std::string msg = std::format("{}: {}", impl_->url, what);
        coreLog()->error("Cannot open {}", msg);
        if (error) *error = msg;
        close();
        return false;
    };

    if (!ensureSrt()) return fail("libsrt initialisation failed");
    if (!ep.passphrase.empty() && (ep.passphrase.size() < 10 || ep.passphrase.size() > 79))
        return fail("the passphrase must be 10 to 79 characters");

    if (ep.mode == SrtMode::Caller) {
        if (ep.host.empty() || ep.port == 0) return fail("caller mode needs a host and port");
        std::string why;
        const auto addr = resolveIpv4(ep.host, ep.port, &why);
        if (!addr) return fail(why);
        impl_->remote = *addr;
        coreLog()->info("SRT caller: will connect to {} ({})", toString(*addr), impl_->url);
        return true;
    }

    // Listener: bind and listen now so address/port problems show up immediately.
    impl_->listener = srt_create_socket();
    if (impl_->listener == SRT_INVALID_SOCK) return fail("srt_create_socket() failed: " + lastSrtError());
    std::string why;
    if (!configure(impl_->listener, ep, &why)) return fail(why);
    const sockaddr_in local = ipv4Address(ep.host.empty() ? ep.adapter : ep.host, ep.port);
    if (srt_bind(impl_->listener, reinterpret_cast<const sockaddr*>(&local), sizeof(local)) == SRT_ERROR)
        return fail("bind failed: " + lastSrtError());
    if (srt_listen_callback(impl_->listener, &Impl::onListen, impl_.get()) == SRT_ERROR)
        return fail("srt_listen_callback() failed: " + lastSrtError());
    if (srt_listen(impl_->listener, 1) == SRT_ERROR) return fail("listen failed: " + lastSrtError());

    sockaddr_in bound{};
    int len = sizeof(bound);
    srt_getsockname(impl_->listener, reinterpret_cast<sockaddr*>(&bound), &len);
    impl_->boundPort = ntohs(bound.sin_port);
    coreLog()->info("SRT listener on {}:{}{}", ep.host.empty() ? (ep.adapter.empty() ? "0.0.0.0" : ep.adapter) : ep.host,
                    impl_->boundPort, ep.passphrase.empty() ? "" : " (encrypted)");
    return true;
}

void SrtInput::run(const DataSink& onData, const IdleSink& onIdle, const std::atomic<bool>& stop)
{
    Impl& m = *impl_;
    const SrtEndpoint& ep = m.endpoint;
    const bool listenerMode = ep.mode == SrtMode::Listener;
    if (listenerMode && m.listener == SRT_INVALID_SOCK) return;
    if (!ensureSrt()) return;

    using Clock = std::chrono::steady_clock;
    const auto start = Clock::now();
    auto elapsed = [&] { return std::chrono::duration_cast<Time>(Clock::now() - start); };

    SrtStats stats;
    stats.mode = ep.mode;
    stats.localPort = m.boundPort;
    stats.state = listenerMode ? SrtConnectionState::Listening : SrtConnectionState::Connecting;

    const int eid = srt_epoll_create();
    if (eid < 0) {
        coreLog()->error("SRT: srt_epoll_create() failed: {}", lastSrtError());
        return;
    }
    srt_epoll_set(eid, SRT_EPOLL_ENABLE_EMPTY); // a caller waiting to retry has nothing to watch

    const int inEvents = SRT_EPOLL_IN | SRT_EPOLL_ERR;
    const int connectEvents = SRT_EPOLL_OUT | SRT_EPOLL_ERR;
    if (listenerMode) srt_epoll_add_usock(eid, m.listener, &inEvents);

    SRTSOCKET conn = SRT_INVALID_SOCK;       // the connected socket
    SRTSOCKET connecting = SRT_INVALID_SOCK; // caller: attempt in progress
    Time nextAttempt{0};
    Time nextStats{0};
    bool firstMessage = true; // no gap measured before the first message of a connection
    Time gapWindowStart{0};
    Time gapWindowMax{0};
    std::uint64_t failuresInARow = 0;
    SRT_TRACEBSTATS base{}; // counters of connections that have ended
    std::vector<char> buffer(kMaxMessage);

    auto updateStats = [&](bool final) {
        if (conn == SRT_INVALID_SOCK) return;
        SRT_TRACEBSTATS p{};
        // clear=1 resets the interval fields (rate, retransmissions received) on each
        // call; totals are unaffected. instantaneous=1 gives the current RTT/buffer.
        if (srt_bistats(conn, &p, 1, 1) == SRT_ERROR) return;
        stats.packetsReceived = static_cast<std::uint64_t>(base.pktRecvTotal + p.pktRecvTotal);
        stats.packetsLost = static_cast<std::uint64_t>(base.pktRcvLossTotal + p.pktRcvLossTotal);
        stats.packetsRetransmitted += static_cast<std::uint64_t>(std::max(p.pktRcvRetrans, 0));
        stats.packetsDropped = static_cast<std::uint64_t>(base.pktRcvDropTotal + p.pktRcvDropTotal);
        stats.packetsUndecrypted = static_cast<std::uint64_t>(base.pktRcvUndecryptTotal + p.pktRcvUndecryptTotal);
        stats.bytesReceived = base.byteRecvTotal + p.byteRecvTotal;
        stats.rttMs = p.msRTT;
        stats.bandwidthMbps = p.mbpsBandwidth;
        stats.receiveRateMbps = p.mbpsRecvRate;
        stats.latencyMs = p.msRcvTsbPdDelay;
        stats.receiveBufferMs = p.msRcvBuf;
        stats.flightPackets = p.pktFlightSize;
        int km = 0;
        int len = sizeof(km);
        if (srt_getsockflag(conn, SRTO_RCVKMSTATE, &km, &len) != SRT_ERROR) {
            stats.keyState = keyStateName(km);
            stats.encrypted = km == SRT_KM_S_SECURED;
        }
        if (final) {
            base.pktRecvTotal += p.pktRecvTotal;
            base.pktRcvLossTotal += p.pktRcvLossTotal;
            base.pktRcvDropTotal += p.pktRcvDropTotal;
            base.pktRcvUndecryptTotal += p.pktRcvUndecryptTotal;
            base.byteRecvTotal += p.byteRecvTotal;
        }
    };

    auto onConnected = [&](SRTSOCKET s, const std::string& peer, Time now) {
        conn = s;
        srt_epoll_add_usock(eid, conn, &inEvents);
        stats.state = SrtConnectionState::Connected;
        stats.peer = peer;
        stats.connectedAt = now;
        stats.lastError.clear();
        ++stats.connections;
        m.busy = true;
        failuresInARow = 0;
        firstMessage = true;
        if (listenerMode) {
            char sid[513] = {};
            int len = sizeof(sid) - 1;
            stats.streamId = srt_getsockflag(conn, SRTO_STREAMID, sid, &len) != SRT_ERROR
                                 ? std::string(sid, static_cast<std::size_t>(std::max(len, 0)))
                                 : std::string();
        }
        int keyLen = 0;
        int len = sizeof(keyLen);
        srt_getsockflag(conn, SRTO_PBKEYLEN, &keyLen, &len);
        stats.keyLength = keyLen;
        updateStats(false);
        coreLog()->info("SRT connected {} {}{} (latency {} ms, {})", listenerMode ? "from" : "to", peer,
                        stats.streamId.empty() ? "" : std::format(", stream ID '{}'", stats.streamId),
                        stats.latencyMs, stats.keyState.empty() ? "unsecured" : stats.keyState);
    };

    auto disconnect = [&](const std::string& reason, Time now) {
        updateStats(true);
        srt_epoll_remove_usock(eid, conn);
        srt_close(conn);
        conn = SRT_INVALID_SOCK;
        m.busy = false;
        ++stats.disconnects;
        stats.lastError = reason;
        stats.state = listenerMode ? SrtConnectionState::Listening : SrtConnectionState::Connecting;
        stats.rttMs = stats.bandwidthMbps = stats.receiveRateMbps = 0.0;
        stats.receiveBufferMs = stats.flightPackets = 0;
        stats.encrypted = false;
        stats.keyState.clear();
        nextAttempt = now + kRetryDelay;
        coreLog()->warn("SRT connection {} {} lost: {}", listenerMode ? "from" : "to", stats.peer, reason);
    };

    auto connectFailed = [&](const std::string& reason, Time now) {
        srt_epoll_remove_usock(eid, connecting);
        srt_close(connecting);
        connecting = SRT_INVALID_SOCK;
        ++stats.failedAttempts;
        ++failuresInARow;
        nextAttempt = now + kRetryDelay;
        // Warn on the first failure and when the reason changes; retries are debug.
        if (failuresInARow == 1 || reason != stats.lastError)
            coreLog()->warn("SRT connection to {} failed: {} (retrying every {} s)", toString(m.remote), reason,
                            std::chrono::duration_cast<std::chrono::seconds>(kRetryDelay).count());
        else
            coreLog()->debug("SRT connection to {} failed again: {}", toString(m.remote), reason);
        stats.lastError = reason;
    };

    auto startConnect = [&](Time now) {
        std::string why;
        connecting = srt_create_socket();
        bool ok = connecting != SRT_INVALID_SOCK;
        if (!ok) why = "srt_create_socket() failed: " + lastSrtError();
        if (ok) ok = configure(connecting, ep, &why);
        if (ok && !ep.adapter.empty()) {
            const sockaddr_in local = ipv4Address(ep.adapter, 0);
            ok = srt_bind(connecting, reinterpret_cast<const sockaddr*>(&local), sizeof(local)) != SRT_ERROR;
            if (!ok) why = std::format("bind to adapter {} failed: {}", ep.adapter, lastSrtError());
        }
        if (ok) {
            srt_epoll_add_usock(eid, connecting, &connectEvents);
            ok = srt_connect(connecting, reinterpret_cast<const sockaddr*>(&m.remote), sizeof(m.remote)) != SRT_ERROR;
            if (!ok) why = rejectText(connecting) + " (" + lastSrtError() + ")";
        }
        if (!ok) {
            if (connecting == SRT_INVALID_SOCK) {
                ++stats.failedAttempts;
                nextAttempt = now + kRetryDelay;
                stats.lastError = why;
                coreLog()->warn("SRT: {}", why);
            } else {
                connectFailed(why, now);
            }
        }
    };

    auto handleMessage = [&](int n, Time now) {
        if (now - gapWindowStart >= 1s) {
            stats.maxGapRecent = gapWindowMax;
            gapWindowMax = Time{0};
            gapWindowStart = now;
        }
        if (!firstMessage) {
            const Time gap = now - stats.lastArrival;
            gapWindowMax = std::max(gapWindowMax, gap);
            stats.maxGap = std::max(stats.maxGap, gap);
        }
        firstMessage = false;
        stats.lastArrival = now;
        ++stats.messages;
        std::span<const std::uint8_t> d(reinterpret_cast<const std::uint8_t*>(buffer.data()), static_cast<std::size_t>(n));
        if (d[0] != kSyncByte || d.size() % kTsPacketSize != 0) ++stats.nonTsMessages;
        stats.tsPacketsPerMessage = d.size() / kTsPacketSize;
        onData(d, now, stats);
    };

    bool fatal = false;
    while (!stop.load(std::memory_order_relaxed) && !fatal) {
        Time now = elapsed();
        if (!listenerMode && conn == SRT_INVALID_SOCK && connecting == SRT_INVALID_SOCK && now >= nextAttempt) {
            stats.state = SrtConnectionState::Connecting;
            startConnect(now);
        }

        SRT_EPOLL_EVENT events[4];
        const int ready = srt_epoll_uwait(eid, events, 4, kWaitMs);
        now = elapsed();
        if (ready < 0) {
            coreLog()->error("SRT: epoll wait failed: {}", lastSrtError());
            break;
        }
        stats.failedAttempts = std::max(stats.failedAttempts, m.rejected.load());

        bool gotData = false;
        for (int i = 0; i < ready; ++i) {
            const SRTSOCKET s = events[i].fd;
            const int ev = events[i].events;

            if (s == m.listener) {
                sockaddr_in peer{};
                int peerLen = sizeof(peer);
                const SRTSOCKET accepted = srt_accept(m.listener, reinterpret_cast<sockaddr*>(&peer), &peerLen);
                if (accepted == SRT_INVALID_SOCK) {
                    if (srt_getlasterror(nullptr) == SRT_EASYNCRCV) continue;
                    coreLog()->error("SRT: accept failed: {}", lastSrtError());
                    fatal = true;
                    break;
                }
                if (conn != SRT_INVALID_SOCK) { // shouldn't happen: the listen callback rejects while busy
                    srt_close(accepted);
                    continue;
                }
                onConnected(accepted, toString(peer), now);
            } else if (s == connecting) {
                const SRT_SOCKSTATUS st = srt_getsockstate(connecting);
                if (st == SRTS_CONNECTED) {
                    srt_epoll_remove_usock(eid, connecting);
                    const SRTSOCKET c = connecting;
                    connecting = SRT_INVALID_SOCK;
                    onConnected(c, toString(m.remote), now);
                } else if ((ev & SRT_EPOLL_ERR) || st == SRTS_BROKEN || st == SRTS_CLOSED || st == SRTS_NONEXIST) {
                    connectFailed(rejectText(connecting), now);
                }
            } else if (s == conn) {
                // Read everything queued, then check for a broken connection.
                while (conn != SRT_INVALID_SOCK) {
                    const int n = srt_recvmsg2(conn, buffer.data(), static_cast<int>(buffer.size()), nullptr);
                    if (n > 0) {
                        gotData = true;
                        handleMessage(n, elapsed());
                        continue;
                    }
                    if (n == SRT_ERROR && srt_getlasterror(nullptr) == SRT_EASYNCRCV) break;
                    disconnect(n == 0 ? "connection closed" : lastSrtError(), elapsed());
                }
                if (conn != SRT_INVALID_SOCK && (ev & SRT_EPOLL_ERR)) {
                    const SRT_SOCKSTATUS st = srt_getsockstate(conn);
                    disconnect(st == SRTS_BROKEN ? "connection broken (peer closed or timed out)" : "socket error", now);
                }
            }
        }

        now = elapsed();
        if (conn != SRT_INVALID_SOCK && now >= nextStats) {
            updateStats(false);
            nextStats = now + kStatsInterval;
        }
        if (!gotData) {
            if (stats.state == SrtConnectionState::Connected && !firstMessage)
                gapWindowMax = std::max(gapWindowMax, now - stats.lastArrival);
            if (now - gapWindowStart >= 1s) {
                stats.maxGapRecent = gapWindowMax;
                gapWindowMax = Time{0};
                gapWindowStart = now;
            }
            onIdle(now, stats);
        }
    }

    if (conn != SRT_INVALID_SOCK) {
        srt_epoll_remove_usock(eid, conn);
        srt_close(conn);
        m.busy = false;
    }
    if (connecting != SRT_INVALID_SOCK) {
        srt_epoll_remove_usock(eid, connecting);
        srt_close(connecting);
    }
    if (listenerMode) srt_epoll_remove_usock(eid, m.listener);
    srt_epoll_release(eid);
}

} // namespace vid::core

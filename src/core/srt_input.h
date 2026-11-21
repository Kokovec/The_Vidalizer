#pragma once
// SRT input (libsrt, live mode, IPv4) in caller or listener mode, with optional
// AES encryption. The connection is kept up: a caller reconnects and a listener
// accepts the next caller after a disconnect.

#include "core/types.h"

#include <atomic>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>

namespace vid::core {

enum class SrtMode : std::uint8_t {
    Caller,   // connects to a remote listener
    Listener, // waits for a remote caller
};
const char* srtModeName(SrtMode m);

struct SrtEndpoint {
    SrtMode mode = SrtMode::Caller;
    std::string host;      // caller: remote host name or IPv4; listener: local address to bind, empty = any
    std::uint16_t port = 0; // listener: 0 = let the system choose (tests)
    std::string adapter;   // caller: local IPv4 to connect from; listener: bind address if host is empty
    std::string streamId;  // caller: sent to the listener (SRTO_STREAMID)
    std::string passphrase; // empty = unencrypted; otherwise 10-79 characters
    int keyLength = 0;      // AES key bytes: 0 = default (16, or the sender's), 16, 24 or 32
    int latencyMs = 120;    // receiver latency (SRTO_LATENCY); the larger of both sides is used
    int connectTimeoutMs = 3000;
};

// Parses "srt://[host]:port[?mode=caller|listener&streamid=..&passphrase=..&pbkeylen=16|24|32
//                          &latency=ms&adapter=IP&timeout=ms]".
// With no mode=, an empty host means listener ("srt://:9000") and a host means caller.
// Values may be percent-encoded. latency is in milliseconds (srt-live-transmit style;
// ffmpeg's srt:// latency is in microseconds).
std::optional<SrtEndpoint> parseSrtUrl(std::string_view url, std::string* error = nullptr);
// The passphrase is masked unless `withPassphrase`, so the result is safe to show and log.
std::string toUrl(const SrtEndpoint& endpoint, bool withPassphrase = false);
bool looksLikeSrtUrl(std::string_view text);

enum class SrtConnectionState : std::uint8_t {
    Idle,       // not started
    Connecting, // caller: connection attempt in progress (or waiting to retry)
    Listening,  // listener: waiting for a caller
    Connected,
};
const char* srtStateName(SrtConnectionState s);

struct SrtStats {
    SrtMode mode = SrtMode::Caller;
    SrtConnectionState state = SrtConnectionState::Idle;
    std::uint16_t localPort = 0; // listener
    std::string peer;            // "ip:port" of the current (or last) peer
    std::string streamId;        // listener: what the caller sent
    std::uint64_t connections = 0; // successful connections so far
    std::uint64_t disconnects = 0;
    std::uint64_t failedAttempts = 0; // caller: failed connection attempts; listener: rejected callers
    std::string lastError;            // why the last attempt failed or the connection ended
    Time connectedAt{0};

    // Encryption of the current connection.
    bool encrypted = false;
    int keyLength = 0;
    std::string keyState; // "unsecured", "secured", "no secret", "bad secret", ...

    // libsrt counters, summed over all connections.
    std::uint64_t packetsReceived = 0;
    std::uint64_t packetsLost = 0;          // detected as missing (before retransmission)
    std::uint64_t packetsRetransmitted = 0; // retransmitted packets received
    std::uint64_t packetsDropped = 0;       // missing at play time (too late): data lost for good
    std::uint64_t packetsUndecrypted = 0;
    std::uint64_t bytesReceived = 0;
    // Current connection.
    double rttMs = 0.0;
    double bandwidthMbps = 0.0;   // estimated link capacity
    double receiveRateMbps = 0.0;
    int latencyMs = 0;            // negotiated receiver latency
    int receiveBufferMs = 0;      // data buffered, waiting for its play time
    int flightPackets = 0;

    // Messages handed to the analyzer.
    std::uint64_t messages = 0;
    std::size_t tsPacketsPerMessage = 0; // in the latest message
    std::uint64_t nonTsMessages = 0;
    Time lastArrival{0};
    Time maxGap{0};       // largest gap between messages while connected
    Time maxGapRecent{0}; // largest gap in the last complete 1 s window
};

class SrtInput {
public:
    using DataSink = std::function<void(std::span<const std::uint8_t> ts, Time arrival, const SrtStats& stats)>;
    // Called about every 100 ms while nothing arrives (including while not connected).
    using IdleSink = std::function<void(Time now, const SrtStats& stats)>;

    SrtInput();
    ~SrtInput();
    SrtInput(const SrtInput&) = delete;
    SrtInput& operator=(const SrtInput&) = delete;

    // Checks the settings; a listener also binds and listens here, a caller resolves
    // the host. Errors are logged and returned.
    bool open(const SrtEndpoint& endpoint, std::string* error = nullptr);
    void close();

    // Connects/accepts and receives until `stop` is set, reconnecting as needed.
    // Returns early only on an unrecoverable error. Times are relative to the
    // start of run().
    void run(const DataSink& onData, const IdleSink& onIdle, const std::atomic<bool>& stop);

    const SrtEndpoint& endpoint() const;
    std::uint16_t boundPort() const; // listener

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace vid::core

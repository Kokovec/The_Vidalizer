#pragma once
// HTTP + WebSocket API over a ProbeManager (civetweb), and static files for the web UI.
//
// REST (JSON):
//   GET    /api/info                         version, indicator table
//   GET    /api/interfaces                   the server's IPv4 interfaces [{"name", "address"}]
//   GET    /api/probes                       probe summaries
//   POST   /api/probes                       {"source", "name"?, "realtime"?, "priority3"?, "capture"?, "captureDir"?, "autostart"?}
//   GET    /api/probes/{id}                  summary
//   DELETE /api/probes/{id}
//   POST   /api/probes/{id}/start            (re)start with fresh counters; optional body {"realtime"?, "priority3"?, "capture"?, "captureDir"?, "name"?} changes settings first
//   POST   /api/probes/{id}/stop
//   GET    /api/probes/{id}/snapshot         everything the panels show
//   GET    /api/probes/{id}/{alarms|errors|bitrates|clips|cues}?since=SEQ&limit=N   (cues: SCTE 35)
//   GET    /api/probes/{id}/video.mjpg?pid=N&width=960&quality=5&fps=10   MJPEG (multipart) for an <img>;
//          decodes only while open. pid omitted: the first video stream.
//   GET    /api/probes/{id}/video.jpg       the newest picture
//   GET    /api/probes/{id}/report/{stream|tr101290|alarms}.txt   plain-text report, as a download (?inline=1: shown)
// WebSocket /ws: send {"subscribe": ["1", "2"]} or {"subscribe": "*"}. The server sends
//   {"type": "hello", ...} on connect, {"type": "probes", "probes": [...]} every second,
//   and for subscribed probes {"type": "snapshot", "probe", "data"} 5 times a second and
//   {"type": "events", "probe", "run", "alarms"?, "errors"?, "bitrates"?, "clips"?, "cues"?} as they come.

#include "server/probes.h"

#include <memory>
#include <string>

namespace vid::server {

class ApiServer {
public:
    struct Options {
        std::string listen = "127.0.0.1:8080"; // civetweb listening_ports syntax ("8080" = all interfaces)
        std::filesystem::path webRoot;         // the built web UI; empty or missing: a built-in status page
    };

    explicit ApiServer(ProbeManager& probes);
    ~ApiServer();
    ApiServer(const ApiServer&) = delete;
    ApiServer& operator=(const ApiServer&) = delete;

    bool start(const Options& options, std::string* error = nullptr);
    void stop();
    int port() const; // the port actually listened on (0 if not running)

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace vid::server

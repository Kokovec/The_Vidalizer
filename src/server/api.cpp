#include "server/api.h"

#include "core/log.h"

#include <civetweb.h>

#include <algorithm>
#include <atomic>
#include <charconv>
#include <cstring>
#include <mutex>
#include <set>
#include <string_view>
#include <vector>

namespace vid::server {

namespace {

constexpr std::size_t kMaxBody = 1 << 20;

// Shown at "/" when the web UI hasn't been built: the API works without it.
constexpr const char* kStatusPage = R"html(<!doctype html>
<html lang="en"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width, initial-scale=1">
<title>Vidalizer server</title>
<style>
:root { color-scheme: dark; --bg:#14161a; --fg:#d8dbe0; --dim:#8a9099; --red:#ff6161; --amber:#f0b429; --green:#4cc38a; }
body { background:var(--bg); color:var(--fg); font:14px/1.4 system-ui, sans-serif; margin:16px; }
h1 { font-size:18px; margin:0 0 4px; } p { color:var(--dim); margin:0 0 16px; }
table { border-collapse:collapse; width:100%; } th, td { text-align:left; padding:4px 8px; border-bottom:1px solid #2a2e35; }
th { color:var(--dim); font-weight:normal; } .p1 { color:var(--red); } .p2 { color:var(--amber); } .ok { color:var(--green); }
form { margin-top:16px; display:flex; gap:8px; flex-wrap:wrap; } input[type=text] { flex:1; min-width:240px; }
input, button { background:#1e2127; color:var(--fg); border:1px solid #333842; padding:4px 8px; }
</style></head><body>
<h1>Vidalizer server</h1>
<p>The web UI isn't built yet; this page lists the probes from the API (<code>/api/probes</code>, WebSocket <code>/ws</code>).</p>
<table><thead><tr><th>Id</th><th>Name</th><th>Source</th><th>State</th><th>Bitrate</th><th>Active alarms</th><th>P1 / P2 / P3 / PES errors</th></tr></thead>
<tbody id="rows"></tbody></table>
<form id="add"><input type="text" id="src" placeholder="file path, or udp://, rtp://, srt:// URL">
<input type="text" id="name" placeholder="name (optional)" style="flex:0 1 160px">
<label><input type="checkbox" id="rt"> real time</label><button>Add probe</button></form>
<script>
const rows = document.getElementById('rows');
function render(list) {
  rows.innerHTML = '';
  for (const p of list) {
    const tr = document.createElement('tr');
    const cls = p.worstActivePriority === 1 ? 'p1' : p.worstActivePriority === 2 ? 'p2' : 'ok';
    const cells = [p.id, p.config.name, p.config.source, p.startError ? 'failed: ' + p.startError : p.state,
                   (p.bitrate / 1e6).toFixed(3) + ' Mbit/s', p.activeAlarms, p.errorsByPriority.join(' / ')];
    cells.forEach((c, i) => { const td = document.createElement('td'); td.textContent = c; if (i === 5) td.className = cls; tr.appendChild(td); });
    rows.appendChild(tr);
  }
}
function connect() {
  const ws = new WebSocket((location.protocol === 'https:' ? 'wss://' : 'ws://') + location.host + '/ws');
  ws.onmessage = (m) => { const msg = JSON.parse(m.data); if (msg.type === 'probes') render(msg.probes); };
  ws.onclose = () => setTimeout(connect, 1000);
}
connect();
document.getElementById('add').onsubmit = async (e) => {
  e.preventDefault();
  const body = { source: document.getElementById('src').value, name: document.getElementById('name').value,
                 realtime: document.getElementById('rt').checked };
  const r = await fetch('/api/probes', { method: 'POST', headers: { 'Content-Type': 'application/json' }, body: JSON.stringify(body) });
  if (!r.ok) alert((await r.json()).error);
};
</script></body></html>
)html";

const char* statusText(int status)
{
    switch (status) {
    case 200: return "OK";
    case 201: return "Created";
    case 204: return "No Content";
    case 400: return "Bad Request";
    case 404: return "Not Found";
    case 405: return "Method Not Allowed";
    case 413: return "Payload Too Large";
    default: return "Error";
    }
}

void sendBody(mg_connection* conn, int status, std::string_view type, std::string_view body)
{
    mg_printf(conn,
              "HTTP/1.1 %d %s\r\nContent-Type: %.*s\r\nContent-Length: %llu\r\nCache-Control: no-store\r\n"
              "Access-Control-Allow-Origin: *\r\nConnection: close\r\n\r\n",
              status, statusText(status), static_cast<int>(type.size()), type.data(),
              static_cast<unsigned long long>(body.size()));
    if (!body.empty()) mg_write(conn, body.data(), body.size());
}

void sendJson(mg_connection* conn, int status, const Json& j)
{
    sendBody(conn, status, "application/json; charset=utf-8", j.dump(-1, ' ', false, Json::error_handler_t::replace));
}

void sendError(mg_connection* conn, int status, std::string_view message)
{
    sendJson(conn, status, Json{{"error", message}});
}

std::vector<std::string_view> splitPath(std::string_view path)
{
    std::vector<std::string_view> parts;
    while (!path.empty()) {
        const auto slash = path.find('/');
        const auto part = path.substr(0, slash);
        if (!part.empty()) parts.push_back(part);
        if (slash == std::string_view::npos) break;
        path.remove_prefix(slash + 1);
    }
    return parts;
}

std::uint64_t queryNumber(const mg_request_info* ri, const char* name, std::uint64_t fallback)
{
    if (!ri->query_string) return fallback;
    char buf[32];
    const int n = mg_get_var(ri->query_string, std::strlen(ri->query_string), name, buf, sizeof buf);
    if (n <= 0) return fallback;
    std::uint64_t v = 0;
    const auto [end, ec] = std::from_chars(buf, buf + n, v);
    return ec == std::errc() && end == buf + n ? v : fallback;
}

} // namespace

struct ApiServer::Impl {
    ProbeManager& probes;
    mg_context* ctx = nullptr;
    int port = 0;
    std::atomic<bool> stopping{false}; // ends video streams, so mg_stop() can finish

    // WebSocket clients and what each is subscribed to.
    struct Client {
        bool all = false;
        std::set<std::string> probes;
        std::unique_ptr<ProbeManager::AudioWatch> audio; // meters for one probe, while this client shows them
    };
    std::mutex wsMutex;
    std::map<mg_connection*, Client> clients;

    explicit Impl(ProbeManager& p) : probes(p) {}

    // ---- REST --------------------------------------------------------------
    static int onApi(mg_connection* conn, void* self) { return static_cast<Impl*>(self)->api(conn); }

    int api(mg_connection* conn)
    {
        const mg_request_info* ri = mg_get_request_info(conn);
        const std::string_view method = ri->request_method;
        const auto parts = splitPath(ri->local_uri ? ri->local_uri : "");
        // parts[0] == "api"
        try {
            if (method == "OPTIONS") { // CORS preflight (the Vite dev server is another origin)
                mg_printf(conn, "HTTP/1.1 204 No Content\r\nAccess-Control-Allow-Origin: *\r\n"
                                "Access-Control-Allow-Methods: GET, POST, DELETE, OPTIONS\r\n"
                                "Access-Control-Allow-Headers: Content-Type\r\nContent-Length: 0\r\n\r\n");
                return 204;
            }
            if (parts.size() == 2 && parts[1] == "interfaces") { // for the add form's interface choices
                Json list = Json::array();
                for (const auto& i : core::listIpv4Interfaces()) list.push_back({{"name", i.name}, {"address", i.address}});
                sendJson(conn, 200, list);
                return 200;
            }
            if (parts.size() == 2 && parts[1] == "info") {
                sendJson(conn, 200, {{"version", VIDALIZER_VERSION}, {"indicators", indicatorTable()}});
                return 200;
            }
            if (parts.size() >= 2 && parts[1] == "probes") return probesRoute(conn, ri, method, parts);
            sendError(conn, 404, "no such API endpoint");
            return 404;
        } catch (const std::exception& e) {
            sendError(conn, 400, e.what());
            return 400;
        }
    }

    int probesRoute(mg_connection* conn, const mg_request_info* ri, std::string_view method,
                    const std::vector<std::string_view>& parts)
    {
        if (parts.size() == 2) {
            if (method == "GET") {
                sendJson(conn, 200, probes.list());
                return 200;
            }
            if (method == "POST") {
                std::string body;
                if (!readBody(conn, ri, body)) {
                    sendError(conn, 413, "request body too large");
                    return 413;
                }
                std::string error;
                const Json j = Json::parse(body, nullptr, false);
                if (j.is_discarded()) {
                    sendError(conn, 400, "the body isn't JSON");
                    return 400;
                }
                const auto config = probeConfigFromJson(j, &error);
                if (!config) {
                    sendError(conn, 400, error);
                    return 400;
                }
                const auto id = probes.add(*config, &error);
                if (!id) {
                    sendError(conn, 400, error);
                    return 400;
                }
                sendJson(conn, 201, *probes.summary(*id));
                return 201;
            }
            sendError(conn, 405, "use GET or POST");
            return 405;
        }
        const std::string id(parts[2]);
        if (parts.size() == 3) {
            if (method == "GET") {
                if (const auto s = probes.summary(id)) {
                    sendJson(conn, 200, *s);
                    return 200;
                }
            } else if (method == "DELETE") {
                if (probes.remove(id)) {
                    sendBody(conn, 204, "text/plain", "");
                    return 204;
                }
            } else {
                sendError(conn, 405, "use GET or DELETE");
                return 405;
            }
            sendError(conn, 404, "no such probe");
            return 404;
        }
        if (parts.size() == 4) {
            const std::string_view what = parts[3];
            if (method == "POST" && (what == "start" || what == "stop")) {
                if (!probes.summary(id)) {
                    sendError(conn, 404, "no such probe");
                    return 404;
                }
                std::string error;
                if (what == "stop") {
                    probes.stop(id);
                } else {
                    // An optional body changes settings for this and later runs ({"realtime": true}).
                    std::string body;
                    if (!readBody(conn, ri, body)) {
                        sendError(conn, 413, "request body too large");
                        return 413;
                    }
                    Json changes;
                    const bool haveChanges = body.find_first_not_of(" \t\r\n") != std::string::npos;
                    if (haveChanges) {
                        changes = Json::parse(body, nullptr, false);
                        if (changes.is_discarded()) {
                            sendError(conn, 400, "the body isn't JSON");
                            return 400;
                        }
                    }
                    if (!probes.start(id, &error, haveChanges ? &changes : nullptr)) {
                        sendError(conn, 400, error);
                        return 400;
                    }
                }
                sendJson(conn, 200, *probes.summary(id));
                return 200;
            }
            if (method == "GET" && what == "video.mjpg") return videoStream(conn, ri, id);
            if (method == "GET" && what == "video.jpg") {
                if (const auto jpeg = probes.latestPicture(id)) {
                    sendBody(conn, 200, "image/jpeg", std::string_view(reinterpret_cast<const char*>(jpeg->data()), jpeg->size()));
                    return 200;
                }
                sendError(conn, 404, "no picture (yet): open the video stream first");
                return 404;
            }
            if (method == "GET" && what == "snapshot") {
                if (const auto s = probes.snapshot(id)) {
                    sendJson(conn, 200, *s);
                    return 200;
                }
                sendError(conn, 404, "no such probe");
                return 404;
            }
            if (method == "GET") {
                if (const auto kind = eventKindFromName(what)) {
                    const auto since = queryNumber(ri, "since", 0);
                    const auto limit = std::min<std::uint64_t>(queryNumber(ri, "limit", 1000), 20000);
                    if (const auto e = probes.events(id, *kind, since, static_cast<std::size_t>(limit))) {
                        sendJson(conn, 200, *e);
                        return 200;
                    }
                    sendError(conn, 404, "no such probe");
                    return 404;
                }
            }
        }
        if (parts.size() == 5 && parts[3] == "report" && method == "GET") { // report/stream.txt etc.
            std::string_view file = parts[4];
            if (!file.ends_with(".txt")) {
                sendError(conn, 404, "reports are .txt: stream.txt, tr101290.txt, alarms.txt");
                return 404;
            }
            file.remove_suffix(4);
            std::string name;
            const auto text = probes.report(id, file, &name);
            if (!text) {
                sendError(conn, 404, probes.summary(id) ? "no such report: stream, tr101290 or alarms" : "no such probe");
                return 404;
            }
            mg_printf(conn,
                      "HTTP/1.1 200 OK\r\nContent-Type: text/plain; charset=utf-8\r\nContent-Length: %llu\r\n"
                      "Content-Disposition: %s; filename=\"%s\"\r\nCache-Control: no-store\r\n"
                      "Access-Control-Allow-Origin: *\r\nConnection: close\r\n\r\n",
                      static_cast<unsigned long long>(text->size()), queryNumber(ri, "inline", 0) ? "inline" : "attachment",
                      name.c_str());
            mg_write(conn, text->data(), text->size());
            return 200;
        }
        sendError(conn, 404, "no such API endpoint");
        return 404;
    }

    // MJPEG (multipart/x-mixed-replace): an <img> shows it as video in any browser.
    // Holds one server thread per viewer for as long as it's open. A finished probe's
    // last picture is resent every 2 s, which is also how a closed browser is noticed
    // (the write fails); with no picture for 30 s the response ends (the page retries).
    int videoStream(mg_connection* conn, const mg_request_info* ri, const std::string& id)
    {
        ProbeManager::VideoOptions o;
        if (const auto pid = queryNumber(ri, "pid", 0x10000); pid < 0x2000) o.pid = static_cast<core::Pid>(pid);
        o.maxWidth = static_cast<int>(std::min<std::uint64_t>(queryNumber(ri, "width", 960), 3840));
        o.quality = static_cast<int>(std::clamp<std::uint64_t>(queryNumber(ri, "quality", 5), 1, 31));
        o.fps = static_cast<int>(std::clamp<std::uint64_t>(queryNumber(ri, "fps", 10), 1, 30));
        auto watch = probes.watchVideo(id, o);
        if (!watch) {
            sendError(conn, 404, "no such probe");
            return 404;
        }
        mg_printf(conn, "HTTP/1.1 200 OK\r\nContent-Type: multipart/x-mixed-replace; boundary=vidframe\r\n"
                        "Cache-Control: no-store\r\nAccess-Control-Allow-Origin: *\r\nConnection: close\r\n\r\n");
        using clock = std::chrono::steady_clock;
        std::vector<std::uint8_t> jpeg;
        auto lastSent = clock::now();
        while (!stopping) {
            const bool fresh = watch->next(jpeg, std::chrono::milliseconds(200));
            if (watch->closed()) break;
            const auto now = clock::now();
            if (!fresh) {
                if (jpeg.empty() && now - lastSent > std::chrono::seconds(30)) break;
                if (jpeg.empty() || now - lastSent < std::chrono::seconds(2)) continue;
            }
            if (mg_printf(conn, "--vidframe\r\nContent-Type: image/jpeg\r\nContent-Length: %llu\r\n\r\n",
                          static_cast<unsigned long long>(jpeg.size())) <= 0 ||
                mg_write(conn, jpeg.data(), jpeg.size()) <= 0 || mg_printf(conn, "\r\n") <= 0)
                break; // the browser went away
            lastSent = now;
        }
        return 200;
    }

    static bool readBody(mg_connection* conn, const mg_request_info* ri, std::string& body)
    {
        if (ri->content_length > static_cast<long long>(kMaxBody)) return false;
        char buf[8192];
        int n;
        while ((n = mg_read(conn, buf, sizeof buf)) > 0) {
            body.append(buf, static_cast<std::size_t>(n));
            if (body.size() > kMaxBody) return false;
        }
        return true;
    }

    static int onStatusPage(mg_connection* conn, void*)
    {
        sendBody(conn, 200, "text/html; charset=utf-8", kStatusPage);
        return 200;
    }

    // ---- WebSocket ---------------------------------------------------------
    static void onWsReady(mg_connection* conn, void* self)
    {
        auto* impl = static_cast<Impl*>(self);
        const std::string hello = Json{{"type", "hello"}, {"version", VIDALIZER_VERSION}, {"indicators", indicatorTable()}}.dump();
        const std::string list = Json{{"type", "probes"}, {"probes", impl->probes.list()}}.dump();
        std::lock_guard lock(impl->wsMutex);
        impl->clients[conn] = {};
        write(conn, hello);
        write(conn, list);
    }

    static int onWsData(mg_connection* conn, int flags, char* data, std::size_t len, void* self)
    {
        auto* impl = static_cast<Impl*>(self);
        const int opcode = flags & 0x0F;
        if (opcode == MG_WEBSOCKET_OPCODE_CONNECTION_CLOSE) return 0;
        if (opcode != MG_WEBSOCKET_OPCODE_TEXT) return 1;
        const Json msg = Json::parse(std::string_view(data, len), nullptr, false);
        if (!msg.is_object()) return 1;
        if (msg.contains("subscribe")) {
            bool all = false;
            std::set<std::string> ids;
            const Json& s = msg["subscribe"];
            if (s.is_string() && s.get<std::string>() == "*")
                all = true;
            else if (s.is_array())
                for (const auto& id : s)
                    if (id.is_string()) ids.insert(id.get<std::string>());
            std::lock_guard lock(impl->wsMutex);
            Client& c = impl->clients[conn];
            c.all = all;
            c.probes = std::move(ids);
        }
        if (msg.contains("audio")) { // {"audio": "ID"} meters on for that probe, {"audio": null} off
            const Json& a = msg["audio"];
            std::unique_ptr<ProbeManager::AudioWatch> next;
            if (a.is_string()) next = impl->probes.watchAudio(a.get<std::string>());
            std::unique_ptr<ProbeManager::AudioWatch> old; // released outside the lock (may join a thread)
            {
                std::lock_guard lock(impl->wsMutex);
                old = std::exchange(impl->clients[conn].audio, std::move(next));
            }
        }
        return 1;
    }

    static void onWsClose(const mg_connection* conn, void* self)
    {
        auto* impl = static_cast<Impl*>(self);
        std::unique_ptr<ProbeManager::AudioWatch> audio; // released outside the lock
        std::lock_guard lock(impl->wsMutex);
        const auto it = impl->clients.find(const_cast<mg_connection*>(conn));
        if (it == impl->clients.end()) return;
        audio = std::move(it->second.audio);
        impl->clients.erase(it);
    }

    static void write(mg_connection* conn, const std::string& text) // caller holds wsMutex
    {
        mg_lock_connection(conn);
        mg_websocket_write(conn, MG_WEBSOCKET_OPCODE_TEXT, text.data(), text.size());
        mg_unlock_connection(conn);
    }

    // After each pump: events as they come, snapshots at 5 Hz, the probe list at 1 Hz.
    void onPump(const ProbeManager::PumpResult& r)
    {
        std::set<std::string> wanted; // probes some client is subscribed to
        bool anyAll = false, anyClient = false;
        {
            std::lock_guard lock(wsMutex);
            anyClient = !clients.empty();
            for (const auto& [conn, c] : clients) {
                anyAll = anyAll || c.all;
                wanted.insert(c.probes.begin(), c.probes.end());
            }
        }
        if (!anyClient) return;
        const bool sendSnapshots = r.tick % 2 == 0;
        const bool sendList = r.tick % 10 == 0;

        std::map<std::string, std::vector<std::string>> perProbe; // messages for a probe's subscribers
        auto interested = [&](const std::string& id) { return anyAll || wanted.contains(id); };
        for (const auto& [id, ev] : r.events) {
            if (!interested(id)) continue;
            Json msg = ev;
            msg["type"] = "events";
            msg["probe"] = id;
            perProbe[id].push_back(msg.dump(-1, ' ', false, Json::error_handler_t::replace));
        }
        if (sendSnapshots)
            for (const auto& id : probes.ids())
                if (interested(id))
                    if (const auto s = probes.snapshot(id))
                        perProbe[id].push_back(Json{{"type", "snapshot"}, {"probe", id}, {"data", *s}}.dump(
                            -1, ' ', false, Json::error_handler_t::replace));
        std::string list;
        if (sendList) list = Json{{"type", "probes"}, {"probes", probes.list()}}.dump(-1, ' ', false, Json::error_handler_t::replace);

        std::lock_guard lock(wsMutex);
        for (const auto& [conn, c] : clients) {
            for (const auto& [id, messages] : perProbe)
                if (c.all || c.probes.contains(id))
                    for (const auto& m : messages) write(conn, m);
            if (sendList) write(conn, list);
        }
    }
};

ApiServer::ApiServer(ProbeManager& probes) : impl_(std::make_unique<Impl>(probes)) {}

ApiServer::~ApiServer() { stop(); }

bool ApiServer::start(const Options& options, std::string* error)
{
    stop();
    static std::once_flag libraryInit;
    std::call_once(libraryInit, [] { mg_init_library(0); });

    const bool haveWeb = !options.webRoot.empty() && std::filesystem::is_directory(options.webRoot);
    const std::string root = haveWeb ? utf8(options.webRoot) : std::string();
    // static_file_max_age 0: browsers revalidate (ETag) on every load. civetweb's default
    // (an hour) kept serving an old index.html, pointing at the old build's scripts.
    std::vector<const char*> opts = {"listening_ports", options.listen.c_str(), "num_threads", "32", // video streams hold one each
                                     "enable_directory_listing", "no", "static_file_max_age", "0"};
    if (haveWeb) {
        opts.push_back("document_root");
        opts.push_back(root.c_str());
    }
    opts.push_back(nullptr);

    impl_->stopping = false;
    mg_callbacks callbacks{};
    callbacks.log_message = [](const mg_connection*, const char* message) {
        core::coreLog()->warn("HTTP: {}", message);
        return 1;
    };
    impl_->ctx = mg_start(&callbacks, nullptr, opts.data());
    if (!impl_->ctx) {
        if (error) *error = "couldn't listen on " + options.listen + " (in use, or not a valid address)";
        return false;
    }
    mg_set_request_handler(impl_->ctx, "/api", &Impl::onApi, impl_.get());
    mg_set_websocket_handler(impl_->ctx, "/ws", nullptr, &Impl::onWsReady, &Impl::onWsData, &Impl::onWsClose, impl_.get());
    if (!haveWeb) mg_set_request_handler(impl_->ctx, "/$", &Impl::onStatusPage, nullptr);

    mg_server_port ports[4]{};
    const int n = mg_get_server_ports(impl_->ctx, 4, ports);
    impl_->port = n > 0 ? ports[0].port : 0;

    impl_->probes.setPumpListener([impl = impl_.get()](const ProbeManager::PumpResult& r) { impl->onPump(r); });
    core::coreLog()->info("Listening on {} (port {}); web UI: {}", options.listen, impl_->port,
                    haveWeb ? root : std::string("not built, serving a status page"));
    return true;
}

void ApiServer::stop()
{
    if (!impl_ || !impl_->ctx) return;
    impl_->stopping = true;
    impl_->probes.setPumpListener(nullptr);
    mg_stop(impl_->ctx);
    impl_->ctx = nullptr;
    impl_->port = 0;
    std::map<mg_connection*, Impl::Client> clients; // declared first: destroyed after the lock is released
    std::lock_guard lock(impl_->wsMutex);
    clients.swap(impl_->clients); // (their audio watches may join a thread)
}

int ApiServer::port() const { return impl_ ? impl_->port : 0; }

} // namespace vid::server

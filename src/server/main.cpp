// vidalizer-server: runs probes headless and serves them over HTTP/WebSocket.
//
//   vidalizer-server [--listen ADDR:PORT] [--web DIR] [--probe NAME=SOURCE]... [--realtime]
//                    [--capture] [-v|-vv] [--diag-log FILE]
//
// --listen   default 127.0.0.1:8080 (this machine only); "8080" listens on all interfaces
// --web      the built web UI (default: web/dist in the source tree, else next to the exe)
// --probe    adds and starts a probe; SOURCE is a file or a udp:// rtp:// srt:// URL
// --realtime pace file probes given with --probe at the PCR rate
// --capture  capture TS clips around alarms for probes given with --probe

#include "app/logging.h"
#include "server/api.h"
#include "server/probes.h"

#include <atomic>
#include <csignal>
#include <cstdio>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

std::atomic<bool> g_quit{false};

void onSignal(int) { g_quit = true; }

void usage()
{
    std::fputs("usage: vidalizer-server [--listen ADDR:PORT] [--web DIR] [--probe NAME=SOURCE]... [--realtime]\n"
               "                        [--capture] [-v|-vv] [--diag-log FILE]\n",
               stderr);
}

std::filesystem::path defaultWebRoot(const char* argv0)
{
#ifdef VIDALIZER_WEB_DIR
    const std::filesystem::path dev = std::filesystem::path(VIDALIZER_WEB_DIR) / "dist";
    if (std::filesystem::is_directory(dev)) return dev;
#endif
    std::error_code ec;
    const auto exe = std::filesystem::absolute(argv0, ec);
    return exe.parent_path() / "web";
}

} // namespace

int main(int argc, char** argv)
{
    using namespace vid;
    server::ApiServer::Options apiOptions;
    std::vector<std::pair<std::string, std::string>> probeArgs; // name, source
    bool realtime = false, capture = false;
    int verbosity = 1; // info
    std::optional<std::filesystem::path> diagLog;
    std::optional<std::filesystem::path> webRoot;

    for (int i = 1; i < argc; ++i) {
        const std::string_view a = argv[i];
        auto next = [&]() -> const char* {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "%s needs a value\n", argv[i]);
                std::exit(2);
            }
            return argv[++i];
        };
        if (a == "--listen") apiOptions.listen = next();
        else if (a == "--web") webRoot = server::pathFromUtf8(next());
        else if (a == "--probe") {
            const std::string v = next();
            const auto eq = v.find('=');
            if (eq == std::string::npos) probeArgs.emplace_back("", v);
            else probeArgs.emplace_back(v.substr(0, eq), v.substr(eq + 1));
        }
        else if (a == "--realtime") realtime = true;
        else if (a == "--capture") capture = true;
        else if (a == "-v") verbosity = 1;
        else if (a == "-vv") verbosity = 2;
        else if (a == "--diag-log") diagLog = server::pathFromUtf8(next());
        else if (a == "-h" || a == "--help") {
            usage();
            return 0;
        } else {
            std::fprintf(stderr, "unknown option: %s\n", argv[i]);
            usage();
            return 2;
        }
    }
    apiOptions.webRoot = webRoot ? *webRoot : defaultWebRoot(argv[0]);

    logging::Options logOptions;
    logOptions.consoleLevel = verbosity >= 2 ? spdlog::level::debug : spdlog::level::info;
    logOptions.file = diagLog ? *diagLog : logging::defaultLogDir() / "vidalizer-server.log";
    logging::init(logOptions);
    spdlog::info("The Vidalizer server {} starting ({} build)", VIDALIZER_VERSION, VIDALIZER_BUILD_TYPE);

    int rc = 0;
    {
        server::ProbeManager probes;
        server::ApiServer api(probes);
        std::string error;
        if (!api.start(apiOptions, &error)) {
            spdlog::error("{}", error);
            rc = 1;
        } else {
            for (const auto& [name, source] : probeArgs) {
                server::ProbeConfig c;
                c.name = name;
                c.source = source;
                c.realtime = realtime;
                c.capture = capture;
                if (!probes.add(c, &error)) spdlog::error("--probe {}: {}", source, error);
            }
            probes.startPump();
            std::signal(SIGINT, onSignal);
            std::signal(SIGTERM, onSignal);
            spdlog::info("Open http://{}/ (Ctrl+C to quit)",
                         apiOptions.listen.find(':') == std::string::npos ? "localhost:" + apiOptions.listen
                                                                          : apiOptions.listen);
            while (!g_quit) std::this_thread::sleep_for(std::chrono::milliseconds(200));
            spdlog::info("Shutting down");
            probes.stopPump(); // first: the pump pushes to the API's WebSocket clients
            api.stop();
        }
    }
    spdlog::info("Exiting with code {}", rc);
    logging::shutdown();
    return rc;
}

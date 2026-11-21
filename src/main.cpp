#define SDL_MAIN_HANDLED
#include <SDL3/SDL_main.h>

#include "app/logging.h"
#include "ui/app.h"

int main(int argc, char** argv)
{
    vid::logging::Options logOptions;
    logOptions.file = vid::logging::defaultLogDir() / "vidalizer.log";
    logOptions.memoryLines = 2000; // for the Log panel
#ifdef NDEBUG
    logOptions.console = false; // release builds have no console window
#else
    logOptions.consoleLevel = spdlog::level::debug;
#endif
    vid::logging::init(logOptions);
    spdlog::info("The Vidalizer {} starting ({} build)", VIDALIZER_VERSION, VIDALIZER_BUILD_TYPE);
    if (auto file = vid::logging::currentLogFile()) spdlog::info("Log file: {}", file->string());

    int rc = 1;
    {
        vid::ui::App app;
        if (app.init()) {
            if (argc > 1) app.openSource(argv[1]); // vidalizer.exe capture.ts | udp://239.1.1.1:1234
            rc = app.run();
        }
    }

    spdlog::info("Exiting with code {}", rc);
    vid::logging::shutdown();
    return rc;
}

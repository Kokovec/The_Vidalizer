#pragma once

#include <spdlog/spdlog.h>

#include <memory>

namespace vid::core {

// Logger for engine diagnostics (notable events only, never per packet). Uses the
// "core" logger when the application registered one, else spdlog's default logger.
inline std::shared_ptr<spdlog::logger> coreLog()
{
    if (auto l = spdlog::get("core")) return l;
    if (auto d = spdlog::default_logger()) return d;
    static const auto silent = std::make_shared<spdlog::logger>("core"); // no sinks
    return silent;
}

} // namespace vid::core

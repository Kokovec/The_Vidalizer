#pragma once
// Small formatting and helper functions shared by the UI files.

#include "core/types.h"

#include <spdlog/spdlog.h>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <format>
#include <memory>
#include <string>

namespace vid::ui {

inline std::shared_ptr<spdlog::logger> uiLog()
{
    if (auto l = spdlog::get("ui")) return l;
    if (auto d = spdlog::default_logger()) return d;
    static const auto silent = std::make_shared<spdlog::logger>("ui");
    return silent;
}

// SDL and ImGui speak UTF-8; std::filesystem::path(std::string) would use the ANSI code page on Windows.
inline std::filesystem::path pathFromUtf8(const std::string& s)
{
    return std::filesystem::path(std::u8string(reinterpret_cast<const char8_t*>(s.data()), s.size()));
}

inline std::string utf8(const std::filesystem::path& p)
{
    const auto s = p.u8string();
    return {reinterpret_cast<const char*>(s.data()), s.size()};
}

// Opens a folder in Explorer, creating it first if needed (defined in app.cpp).
void openFolder(const std::filesystem::path& dir);

inline double seconds(core::Time t) { return std::chrono::duration<double>(t).count(); }

// "01:23:45.678"
inline std::string formatTime(core::Time t)
{
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(t).count();
    return std::format("{:02}:{:02}:{:02}.{:03}", ms / 3600000, (ms / 60000) % 60, (ms / 1000) % 60, ms % 1000);
}

// "3.104 Mbit/s", "150.4 kbit/s", "0 bit/s"
inline std::string formatBitrate(double bps)
{
    if (bps >= 1e6) return std::format("{:.3f} Mbit/s", bps / 1e6);
    if (bps >= 1e3) return std::format("{:.1f} kbit/s", bps / 1e3);
    return std::format("{:.0f} bit/s", bps);
}

// "1.5 MB"
inline std::string formatBytes(std::uint64_t b)
{
    if (b >= 1024ull * 1024 * 1024) return std::format("{:.2f} GB", static_cast<double>(b) / (1024.0 * 1024 * 1024));
    if (b >= 1024ull * 1024) return std::format("{:.1f} MB", static_cast<double>(b) / (1024.0 * 1024));
    if (b >= 1024) return std::format("{:.1f} KB", static_cast<double>(b) / 1024.0);
    return std::format("{} B", b);
}

} // namespace vid::ui

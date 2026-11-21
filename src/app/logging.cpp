#include "app/logging.h"

#include <spdlog/sinks/ringbuffer_sink.h>
#include <spdlog/sinks/rotating_file_sink.h>
#include <spdlog/sinks/stdout_color_sinks.h>

#include <chrono>
#include <cstdlib>
#include <ctime>
#include <format>
#include <mutex>

namespace vid::logging {

namespace {

constexpr const char* kFilePattern = "[%Y-%m-%d %H:%M:%S.%e] [%l] [%n] [t%t] %v";
constexpr const char* kConsolePattern = "%H:%M:%S.%e %^%-5l%$ [%n] %v";
constexpr const char* kLoggerNames[] = {"app", "ui", "core"};

std::mutex g_mutex;
std::shared_ptr<spdlog::sinks::ringbuffer_sink_mt> g_ring;
std::optional<std::filesystem::path> g_file;

std::string localTime(std::chrono::system_clock::time_point tp)
{
    const std::time_t t = std::chrono::system_clock::to_time_t(tp);
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(tp.time_since_epoch()).count() % 1000;
    return std::format("{:02}:{:02}:{:02}.{:03}", tm.tm_hour, tm.tm_min, tm.tm_sec, ms);
}

} // namespace

std::filesystem::path defaultLogDir()
{
    std::filesystem::path base;
#ifdef _WIN32
    if (const wchar_t* v = _wgetenv(L"LOCALAPPDATA"); v && *v) base = v;
#else
    if (const char* v = std::getenv("XDG_STATE_HOME"); v && *v) base = v;
#endif
    if (base.empty()) {
        std::error_code ec;
        base = std::filesystem::temp_directory_path(ec);
    }
    return base / "The_Vidalizer" / "logs";
}

void init(const Options& options)
{
    std::lock_guard lock(g_mutex);
    spdlog::drop_all();
    g_ring.reset();
    g_file.reset();

    std::vector<spdlog::sink_ptr> sinks;
    auto minLevel = spdlog::level::off;
    auto use = [&](spdlog::sink_ptr sink, spdlog::level::level_enum level, const char* pattern) {
        sink->set_level(level);
        sink->set_pattern(pattern);
        sinks.push_back(std::move(sink));
        minLevel = std::min(minLevel, level);
    };

    if (options.console)
        use(std::make_shared<spdlog::sinks::stderr_color_sink_mt>(), options.consoleLevel, kConsolePattern);

    std::string fileError;
    if (options.file) {
        try {
            std::error_code ec;
            std::filesystem::create_directories(options.file->parent_path(), ec);
            use(std::make_shared<spdlog::sinks::rotating_file_sink_mt>(options.file->string(), options.maxFileBytes,
                                                                       options.maxFiles),
                options.fileLevel, kFilePattern);
            g_file = options.file;
        } catch (const spdlog::spdlog_ex& e) {
            fileError = e.what();
        }
    }

    if (options.memoryLines > 0) {
        g_ring = std::make_shared<spdlog::sinks::ringbuffer_sink_mt>(options.memoryLines);
        // The ring keeps the raw message; keep it at the most detailed configured level.
        use(g_ring, options.file ? options.fileLevel : options.consoleLevel, "%v");
    }

    for (const char* name : kLoggerNames) {
        auto logger = std::make_shared<spdlog::logger>(name, sinks.begin(), sinks.end());
        logger->set_level(minLevel);
        logger->flush_on(spdlog::level::warn);
        spdlog::register_logger(logger);
    }
    spdlog::set_default_logger(spdlog::get("app"));
    spdlog::flush_every(std::chrono::seconds(2));

    if (!fileError.empty())
        spdlog::warn("Log file {} could not be opened ({}); logging without it", options.file->string(), fileError);
}

void shutdown()
{
    std::lock_guard lock(g_mutex);
    spdlog::apply_all([](const std::shared_ptr<spdlog::logger>& l) { l->flush(); });
    spdlog::drop_all();
    // drop_all() also clears the default logger; leave a silent one so stray calls are safe.
    spdlog::set_default_logger(std::make_shared<spdlog::logger>("app"));
    g_ring.reset();
    g_file.reset();
}

std::optional<std::filesystem::path> currentLogFile()
{
    std::lock_guard lock(g_mutex);
    return g_file;
}

std::vector<LogLine> recentLines(std::size_t limit)
{
    std::shared_ptr<spdlog::sinks::ringbuffer_sink_mt> ring;
    {
        std::lock_guard lock(g_mutex);
        ring = g_ring;
    }
    if (!ring) return {};

    std::vector<LogLine> out;
    for (const auto& msg : ring->last_raw(limit)) {
        LogLine line;
        line.level = msg.level;
        line.time = localTime(msg.time);
        line.logger.assign(msg.logger_name.data(), msg.logger_name.size());
        line.text.assign(msg.payload.data(), msg.payload.size());
        out.push_back(std::move(line));
    }
    return out;
}

} // namespace vid::logging

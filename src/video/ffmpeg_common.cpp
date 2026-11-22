#include "video/ffmpeg_common.h"

#include "core/log.h"

extern "C" {
#include <libavutil/error.h>
#include <libavutil/log.h>
}

#include <atomic>
#include <chrono>
#include <cstdarg>
#include <mutex>
#include <string_view>

namespace vid::video::detail {

namespace {

// Broken streams make the decoders very chatty, so at most 10 lines per second get through.
void ffmpegLog(void* avcl, int level, const char* fmt, va_list vl)
{
    if (level > AV_LOG_WARNING) return;
    using Clock = std::chrono::steady_clock;
    static std::atomic<std::int64_t> windowStart{0};
    static std::atomic<int> count{0};
    const std::int64_t nowS =
        std::chrono::duration_cast<std::chrono::seconds>(Clock::now().time_since_epoch()).count();
    if (windowStart.exchange(nowS) != nowS) count = 0;
    if (++count > 10) return;

    char line[512];
    int prefix = 1;
    av_log_format_line2(avcl, level, fmt, vl, line, sizeof(line), &prefix);
    std::string_view text(line);
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) text.remove_suffix(1);
    core::coreLog()->debug("ffmpeg: {}", text);
}

} // namespace

void initFfmpeg()
{
    static std::once_flag once;
    std::call_once(once, [] {
        av_log_set_level(AV_LOG_WARNING);
        av_log_set_callback(&ffmpegLog);
    });
}

std::string errorText(int err)
{
    char buf[AV_ERROR_MAX_STRING_SIZE] = {};
    av_strerror(err, buf, sizeof(buf));
    return buf;
}

std::int64_t readTimestamp(const std::uint8_t* p)
{
    return (std::int64_t{(p[0] >> 1) & 0x07} << 30) | (std::int64_t{p[1]} << 22) | (std::int64_t{p[2] >> 1} << 15) |
           (std::int64_t{p[3]} << 7) | (p[4] >> 1);
}

} // namespace vid::video::detail

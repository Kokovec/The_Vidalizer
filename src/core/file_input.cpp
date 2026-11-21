#include "core/file_input.h"

#include "core/analyzer.h"
#include "core/log.h"

#include <algorithm>
#include <optional>
#include <thread>
#include <vector>

namespace vid::core {

bool FileInput::open(const std::filesystem::path& path, std::string* error)
{
    file_.open(path, std::ios::binary);
    if (!file_) {
        coreLog()->error("Cannot open input file {}", path.string());
        if (error) *error = "cannot open " + path.string();
        return false;
    }
    std::error_code ec;
    size_ = std::filesystem::file_size(path, ec);
    if (ec) size_ = 0;
    position_ = 0;
    path_ = path;
    coreLog()->info("Opened input file {} ({} bytes)", path.string(), size_);
    return true;
}

std::size_t FileInput::read(std::span<std::uint8_t> buffer)
{
    file_.read(reinterpret_cast<char*>(buffer.data()), static_cast<std::streamsize>(buffer.size()));
    const auto n = static_cast<std::size_t>(file_.gcount());
    position_ += n;
    return n;
}

void runFile(FileInput& input, const FeedFunction& feed, const FileRunOptions& options, const std::atomic<bool>* stop)
{
    // Small chunks when pacing, so sleeps stay short; large ones otherwise.
    std::vector<std::uint8_t> buffer(options.realtime ? 188 * 64 : 188 * 1024);

    using Clock = std::chrono::steady_clock;
    const auto wallStart = Clock::now();
    auto stopRequested = [&] { return stop && stop->load(std::memory_order_relaxed); };
    std::optional<Time> streamStart;
    Time streamNow{0};

    coreLog()->debug("Reading {}{}", input.path().string(), options.realtime ? " at real-time pace" : "");
    bool stopped = false;
    while (true) {
        if (stopRequested()) {
            stopped = true;
            break;
        }
        const std::size_t n = input.read(buffer);
        if (n == 0) break;
        streamNow = feed(std::span(buffer).first(n), std::chrono::duration_cast<Time>(Clock::now() - wallStart));

        if (options.realtime) {
            if (!streamStart) streamStart = streamNow;
            const auto due = wallStart + (streamNow - *streamStart);
            // Sleep in short slices so a stop request is noticed quickly.
            while (Clock::now() < due && !stopRequested())
                std::this_thread::sleep_for(std::min<Clock::duration>(due - Clock::now(), std::chrono::milliseconds(50)));
        }
    }

    const double wallSec = std::chrono::duration<double>(Clock::now() - wallStart).count();
    coreLog()->info("{} {}: {} of {} bytes in {:.2f} s ({:.3f} s of stream)",
                    stopped ? "Stopped reading" : "Finished reading", input.path().string(), input.position(),
                    input.size(), wallSec, std::chrono::duration<double>(streamNow).count());
}

void runFile(FileInput& input, Analyzer& analyzer, const FileRunOptions& options, const std::atomic<bool>* stop)
{
    runFile(
        input,
        [&](std::span<const std::uint8_t> chunk, Time arrival) {
            analyzer.feed(chunk, arrival);
            return analyzer.now();
        },
        options, stop);
}

} // namespace vid::core

#pragma once

#include "core/types.h"

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <span>
#include <string>

namespace vid::core {

class Analyzer;

class FileInput {
public:
    bool open(const std::filesystem::path& path, std::string* error = nullptr);
    std::size_t read(std::span<std::uint8_t> buffer); // returns 0 at end of file
    std::uint64_t size() const { return size_; }
    std::uint64_t position() const { return position_; }
    const std::filesystem::path& path() const { return path_; }

private:
    std::ifstream file_;
    std::filesystem::path path_;
    std::uint64_t size_ = 0;
    std::uint64_t position_ = 0;
};

struct FileRunOptions {
    bool realtime = false; // pace reading so PCR stream time tracks wall-clock time
};

// Receives each chunk read (with its arrival time) and returns the stream time
// after processing it, which drives real-time pacing.
using FeedFunction = std::function<Time(std::span<const std::uint8_t> chunk, Time arrival)>;

// Reads the whole file through `feed`. Returns early if `stop` becomes true.
void runFile(FileInput& input, const FeedFunction& feed, const FileRunOptions& options = {},
             const std::atomic<bool>* stop = nullptr);

// Convenience overload that feeds an analyzer directly.
void runFile(FileInput& input, Analyzer& analyzer, const FileRunOptions& options = {},
             const std::atomic<bool>* stop = nullptr);

} // namespace vid::core

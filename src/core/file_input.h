#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <fstream>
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

// Reads the whole file into the analyzer. Returns early if `stop` becomes true.
void runFile(FileInput& input, Analyzer& analyzer, const FileRunOptions& options = {},
             const std::atomic<bool>* stop = nullptr);

} // namespace vid::core

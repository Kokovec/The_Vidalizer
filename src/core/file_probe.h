#pragma once
// A quick look at the start of a TS file before analysis, to choose its time base:
// PCR when there is one, otherwise a packet rate estimated from the DVB TDT/TOT UTC
// time stamps (data-only streams, e.g. MPE, often carry no PCR at all).

#include "core/analyzer.h"
#include "core/types.h"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>

namespace vid::core {

struct FileProbe {
    std::uint64_t bytesScanned = 0;
    std::uint64_t packets = 0;
    std::size_t packetSize = 0;
    bool hasPcr = false;
    // TDT/TOT UTC times (seconds since the MJD epoch) and the packets they were in.
    std::uint32_t timeStamps = 0;
    std::optional<std::int64_t> firstUtc, lastUtc;
    std::uint64_t firstUtcPacket = 0, lastUtcPacket = 0;

    // Packets per second between the first and last TDT/TOT, if they're at least
    // `minSpan` seconds apart (they only have 1 s resolution).
    std::optional<double> packetRateFromUtc(int minSpan = 5) const;
};

// Scans at most `maxBytes` from the start of the file; stops early at the first PCR.
std::optional<FileProbe> probeFile(const std::filesystem::path& path, std::uint64_t maxBytes = 64u << 20,
                                   std::string* error = nullptr);

// "2018-05-20 20:59:43" from seconds since the MJD epoch (as in FileProbe).
std::string formatUtc(std::int64_t mjdSeconds);

// The clock to analyze a file with, and a description for reports:
//  - `bitrate` given (bit/s): packet position at that rate;
//  - else PCR, if the file has one;
//  - else packet position at the rate between its first and last TDT/TOT;
//  - else PCR anyway (stream time then stays at 0: no timing checks).
struct FileTimeBase {
    ClockSource clock = ClockSource::Pcr;
    double packetRate = 0.0;    // packets/s, for ClockSource::PacketRate
    std::string description;    // "PCR", "estimated from TDT/TOT: 6.60 Mbit/s (...)", ...
    bool timingAvailable = true;
};
FileTimeBase chooseFileTimeBase(const std::filesystem::path& path, std::optional<double> bitrate = std::nullopt);

} // namespace vid::core

#include "core/file_probe.h"

#include "core/file_input.h"
#include "core/log.h"
#include "core/section.h"
#include "core/ts_framer.h"
#include "core/ts_packet.h"

#include <format>
#include <vector>

namespace vid::core {

namespace {

int bcd(std::uint8_t b) { return (b >> 4) * 10 + (b & 0x0F); }

// UTC_time in a TDT/TOT: 16-bit MJD then hh mm ss in BCD.
std::optional<std::int64_t> utcSeconds(std::span<const std::uint8_t> section)
{
    if (section.size() < 8) return std::nullopt;
    const std::int64_t mjd = (std::int64_t{section[3]} << 8) | section[4];
    const int h = bcd(section[5]), m = bcd(section[6]), s = bcd(section[7]);
    if (h > 23 || m > 59 || s > 59) return std::nullopt;
    return mjd * 86400 + h * 3600 + m * 60 + s;
}

class ProbeListener : public FramerListener {
public:
    explicit ProbeListener(FileProbe& out) : out_(out) {}

    void onPacket(std::span<const std::uint8_t> raw) override
    {
        const TsPacket p = parsePacket(raw);
        ++out_.packets;
        if (p.af.pcr && !p.malformed) out_.hasPcr = true;
        if (p.pid != 0x0014 || p.transportError || p.scrambling) return;
        tdt_.push(p, [this](std::span<const std::uint8_t> s) {
            if (s.empty() || (s[0] != 0x70 && s[0] != 0x73)) return; // TDT, TOT
            const auto t = utcSeconds(s);
            if (!t) return;
            ++out_.timeStamps;
            if (!out_.firstUtc) {
                out_.firstUtc = *t;
                out_.firstUtcPacket = out_.packets;
            }
            out_.lastUtc = *t;
            out_.lastUtcPacket = out_.packets;
        });
    }
    void onSyncAcquired(std::size_t packetSize) override { out_.packetSize = packetSize; }
    void onSyncByteError() override {}
    void onSyncLost() override { tdt_.reset(); }

private:
    FileProbe& out_;
    SectionAssembler tdt_;
};

} // namespace

std::optional<double> FileProbe::packetRateFromUtc(int minSpan) const
{
    if (!firstUtc || !lastUtc || *lastUtc - *firstUtc < minSpan || lastUtcPacket <= firstUtcPacket)
        return std::nullopt;
    return static_cast<double>(lastUtcPacket - firstUtcPacket) / static_cast<double>(*lastUtc - *firstUtc);
}

std::optional<FileProbe> probeFile(const std::filesystem::path& path, std::uint64_t maxBytes, std::string* error)
{
    FileInput input;
    if (!input.open(path, error)) return std::nullopt;
    FileProbe probe;
    ProbeListener listener(probe);
    TsFramer framer(listener);
    std::vector<std::uint8_t> buffer(1 << 20);
    while (probe.bytesScanned < maxBytes && !probe.hasPcr) {
        const std::size_t n = input.read(buffer);
        if (n == 0) break;
        framer.push(std::span(buffer.data(), n));
        probe.bytesScanned += n;
    }
    return probe;
}

FileTimeBase chooseFileTimeBase(const std::filesystem::path& path, std::optional<double> bitrate)
{
    FileTimeBase tb;
    const auto probe = probeFile(path);
    const std::size_t packetSize = probe && probe->packetSize ? probe->packetSize : kTsPacketSize;
    if (bitrate && *bitrate > 0) {
        tb.clock = ClockSource::PacketRate;
        tb.packetRate = *bitrate / (static_cast<double>(packetSize) * 8.0);
        tb.description = std::format("given bitrate: {:.3f} Mbit/s", *bitrate / 1e6);
    } else if (!probe || probe->hasPcr) {
        tb.description = "PCR";
    } else if (const auto rate = probe->packetRateFromUtc()) {
        tb.clock = ClockSource::PacketRate;
        tb.packetRate = *rate;
        tb.description = std::format("no PCR; estimated from TDT/TOT: {:.3f} Mbit/s ({} to {} UTC)",
                                     *rate * static_cast<double>(packetSize) * 8.0 / 1e6, formatUtc(*probe->firstUtc),
                                     formatUtc(*probe->lastUtc));
    } else {
        tb.description = "none: no PCR or TDT/TOT found (give a bitrate)";
        tb.timingAvailable = false;
    }
    coreLog()->info("Time base for {}: {}", path.filename().string(), tb.description);
    return tb;
}

std::string formatUtc(std::int64_t mjdSeconds)
{
    // MJD 40587 is 1970-01-01.
    const std::chrono::sys_seconds t{std::chrono::seconds(mjdSeconds - std::int64_t{40587} * 86400)};
    return std::format("{:%Y-%m-%d %H:%M:%S}", t);
}

} // namespace vid::core

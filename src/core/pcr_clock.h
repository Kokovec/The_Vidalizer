#pragma once

#include "core/types.h"

#include <algorithm>
#include <optional>

namespace vid::core {

// Derives stream time from the PCR of the first PID seen carrying one. Packets
// between PCRs are timed by extrapolating the packet rate measured between the
// last two PCRs, but not past where the next PCR is due (the last PCR interval
// on), so variable-bitrate streams don't run the clock ahead. Handles 33-bit
// wraparound; a discontinuity or an implausible jump rebases the clock without
// moving time backwards. A flagged discontinuity that steps forward less than
// kMaxPcrGap (lost or spliced data, as capture devices flag it) is time that
// passed: elapsed() includes it, the clock itself doesn't (the packets before it
// were already timed, and a jump would fake PAT/PMT gaps).
class PcrClock {
public:
    static constexpr std::uint64_t kPcrWrap = (std::uint64_t{1} << 33) * 300;
    static constexpr std::uint64_t kMaxPcrGap = 27'000'000; // 1 s; larger jumps are discontinuities
    // Extrapolation holds at the next PCR's due time until the packet rate says
    // it's this late, then runs on (a PCR that stopped).
    static constexpr Time kLatePcr = std::chrono::seconds(1);

    // Call once for every packet, in order. Returns the time of this packet.
    Time onPacket(Pid pid, std::optional<std::uint64_t> pcr, bool discontinuity);

    std::optional<Pid> pid() const { return pid_; }
    bool rateKnown() const { return nsPerPacket_ > 0.0; }
    double nsPerPacket() const { return nsPerPacket_; } // between the last two PCRs; 0 = unknown
    // The time the stream spans by its PCR: the clock plus flagged forward steps it didn't take.
    Time elapsed() const { return std::max(Time{0}, last_ + skipped_); }

private:
    Time extrapolate() const;

    std::optional<Pid> pid_;
    std::int64_t intervalNs_ = 0; // between the last two PCRs
    std::uint64_t lastPcr_ = 0;
    Time refTime_{0};
    Time last_{0};
    Time skipped_{0}; // at flagged forward steps: the PCR's step less what the clock took (signed)
    std::uint64_t packetsSince_ = 0;
    double nsPerPacket_ = 0.0;
};

} // namespace vid::core

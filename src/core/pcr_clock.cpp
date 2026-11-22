#include "core/pcr_clock.h"

#include "core/log.h"

#include <algorithm>
#include <format>

namespace vid::core {

Time PcrClock::extrapolate() const
{
    const double ns = static_cast<double>(packetsSince_) * nsPerPacket_;
    // In a variable-bitrate stream the previous interval's packet rate says little
    // about this one: never run past where the next PCR is due (one interval on).
    // If it's more than kLatePcr overdue by the packet rate, run again: the PCR may
    // have stopped, and timeouts must still fire.
    const double interval = static_cast<double>(intervalNs_);
    const double late = static_cast<double>(std::chrono::nanoseconds(kLatePcr).count());
    double held = ns;
    if (intervalNs_ > 0 && ns > interval) held = ns < interval + late ? interval : ns - late;
    return refTime_ + Time{static_cast<std::int64_t>(held)};
}

Time PcrClock::onPacket(Pid pid, std::optional<std::uint64_t> pcr, bool discontinuity)
{
    Time t = extrapolate();

    if (pcr && (!pid_ || *pid_ == pid)) {
        if (!pid_) {
            pid_ = pid;
            refTime_ = t;
        } else {
            const std::uint64_t delta = (*pcr + kPcrWrap - lastPcr_) % kPcrWrap;
            if (!discontinuity && delta > 0 && delta <= kMaxPcrGap && packetsSince_ > 0) {
                const double deltaNs = static_cast<double>(delta) * 1000.0 / 27.0;
                nsPerPacket_ = deltaNs / static_cast<double>(packetsSince_);
                intervalNs_ = static_cast<std::int64_t>(deltaNs);
                refTime_ += Time{static_cast<std::int64_t>(deltaNs)};
            } else if (discontinuity && delta > 0 && delta <= kMaxPcrGap) {
                // A flagged discontinuity stepping forward less than kMaxPcrGap: data was
                // lost or spliced here (capture devices flag it), and the step is the time
                // that passed. The packets since the last PCR were held near it, so jumping
                // the clock now would look like PAT/PMT gaps that weren't there: rebase as
                // for any discontinuity, and count the time the clock didn't add for
                // elapsed() (duration, average bitrates). The last interval's rate is kept.
                const Time step{static_cast<std::int64_t>(static_cast<double>(delta) * 1000.0 / 27.0)};
                skipped_ += step - (t - refTime_); // either way: elapsed() follows the PCR
                refTime_ = t;
            } else {
                coreLog()->debug("PCR discontinuity on PID {:#06x} at {:.3f} s ({}); stream clock rebased", pid,
                                 std::chrono::duration<double>(t).count(),
                                 discontinuity ? std::string("discontinuity_indicator set")
                                               : std::format("PCR jumped {} ticks", static_cast<std::int64_t>(*pcr - lastPcr_)));
                refTime_ = t;
            }
            t = refTime_;
        }
        lastPcr_ = *pcr;
        packetsSince_ = 0;
    }
    ++packetsSince_;

    last_ = std::max(last_, t);
    return last_;
}

} // namespace vid::core

#include "core/pcr_clock.h"

#include "core/log.h"

#include <algorithm>
#include <format>

namespace vid::core {

Time PcrClock::onPacket(Pid pid, std::optional<std::uint64_t> pcr, bool discontinuity)
{
    Time t = refTime_ + Time{static_cast<std::int64_t>(static_cast<double>(packetsSince_) * nsPerPacket_)};

    if (pcr && (!pid_ || *pid_ == pid)) {
        if (!pid_) {
            pid_ = pid;
            refTime_ = t;
        } else {
            const std::uint64_t delta = (*pcr + kPcrWrap - lastPcr_) % kPcrWrap;
            if (!discontinuity && delta > 0 && delta <= kMaxPcrGap && packetsSince_ > 0) {
                const double deltaNs = static_cast<double>(delta) * 1000.0 / 27.0;
                nsPerPacket_ = deltaNs / static_cast<double>(packetsSince_);
                refTime_ += Time{static_cast<std::int64_t>(deltaNs)};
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

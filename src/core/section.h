#pragma once

#include "core/ts_packet.h"

#include <functional>
#include <span>
#include <vector>

namespace vid::core {

// Reassembles PSI/SI sections from the TS packets of one PID.
class SectionAssembler {
public:
    using Sink = std::function<void(std::span<const std::uint8_t> section)>;

    // Feeds one packet of this PID. Each complete section (table_id through the
    // last byte, CRC included) is passed to `sink`.
    void push(const TsPacket& packet, const Sink& sink);

    // Drops any partial section (call on a continuity error).
    void reset();

private:
    void drain(const Sink& sink, bool allowMultiple);

    std::vector<std::uint8_t> buf_;
    bool active_ = false;
};

} // namespace vid::core

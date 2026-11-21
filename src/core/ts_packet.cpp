#include "core/ts_packet.h"

namespace vid::core {

TsPacket parsePacket(std::span<const std::uint8_t> d)
{
    TsPacket p;
    p.transportError = (d[1] & 0x80) != 0;
    p.pusi = (d[1] & 0x40) != 0;
    p.priority = (d[1] & 0x20) != 0;
    p.pid = static_cast<Pid>(((d[1] & 0x1F) << 8) | d[2]);
    p.scrambling = (d[3] >> 6) & 0x3;
    p.adaptationCtrl = (d[3] >> 4) & 0x3;
    p.cc = d[3] & 0x0F;

    std::size_t payloadStart = 4;
    if (p.hasAdaptation()) {
        const std::uint8_t len = d[4];
        // With a payload the field may be 0..182 bytes; without one it must fill the packet (183).
        const std::uint8_t maxLen = p.hasPayload() ? 182 : 183;
        if (len > maxLen) {
            p.malformed = true;
            return p;
        }
        p.af.present = true;
        p.af.length = len;
        if (len > 0) {
            const std::uint8_t flags = d[5];
            p.af.discontinuity = (flags & 0x80) != 0;
            p.af.randomAccess = (flags & 0x40) != 0;
            p.af.esPriority = (flags & 0x20) != 0;
            if ((flags & 0x10) && len >= 7) {
                const std::uint64_t base = (std::uint64_t{d[6]} << 25) | (std::uint64_t{d[7]} << 17) |
                                           (std::uint64_t{d[8]} << 9) | (std::uint64_t{d[9]} << 1) |
                                           (std::uint64_t{d[10]} >> 7);
                const std::uint64_t ext = (std::uint64_t{d[10] & 0x01u} << 8) | d[11];
                p.af.pcr = base * 300 + ext;
            }
        }
        payloadStart = 5 + len;
    }
    if (p.hasPayload())
        p.payload = d.subspan(payloadStart, kTsPacketSize - payloadStart);
    return p;
}

} // namespace vid::core

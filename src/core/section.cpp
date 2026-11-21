#include "core/section.h"

namespace vid::core {

namespace {
constexpr std::size_t kMaxSectionLength = 4093; // private sections; PSI tables use <= 1021
}

void SectionAssembler::reset()
{
    buf_.clear();
    active_ = false;
}

// Emits completed sections from buf_. In a packet with PUSI set, several sections may
// start back to back; otherwise a new section can't start, so leftovers are dropped.
void SectionAssembler::drain(const Sink& sink, bool allowMultiple)
{
    while (true) {
        if (buf_.empty() || buf_[0] == 0xFF) { // 0xFF table_id = stuffing to end of packet
            reset();
            return;
        }
        if (buf_.size() < 3) return;
        const std::size_t sectionLength = ((buf_[1] & 0x0F) << 8) | buf_[2];
        if (sectionLength > kMaxSectionLength) {
            reset();
            return;
        }
        const std::size_t total = 3 + sectionLength;
        if (buf_.size() < total) return;
        sink(std::span<const std::uint8_t>(buf_.data(), total));
        if (!allowMultiple) {
            reset();
            return;
        }
        buf_.erase(buf_.begin(), buf_.begin() + static_cast<std::ptrdiff_t>(total));
    }
}

void SectionAssembler::push(const TsPacket& packet, const Sink& sink)
{
    const auto p = packet.payload;
    if (p.empty()) return;

    if (!packet.pusi) {
        if (!active_) return;
        buf_.insert(buf_.end(), p.begin(), p.end());
        drain(sink, false);
        return;
    }

    const std::size_t pointer = p[0];
    if (1 + pointer > p.size()) { // pointer_field runs past the packet
        reset();
        return;
    }
    if (active_) {
        // Bytes before the pointer finish the previous section.
        buf_.insert(buf_.end(), p.begin() + 1, p.begin() + 1 + static_cast<std::ptrdiff_t>(pointer));
        drain(sink, false);
    }
    reset();
    buf_.assign(p.begin() + 1 + static_cast<std::ptrdiff_t>(pointer), p.end());
    active_ = true;
    drain(sink, true);
}

} // namespace vid::core

#include "core/ts_framer.h"

namespace vid::core {

namespace {
constexpr std::size_t kSizes[] = {188, 204};
}

void TsFramer::reset()
{
    buf_.clear();
    locked_ = false;
    packetSize_ = 0;
    badRun_ = 0;
}

// Looks for kAcquireCount sync bytes at a fixed stride starting at or after `pos`.
// Returns true and sets pos/packetSize_ on success. Returns false if more data is
// needed; pos is then the first byte still worth keeping.
bool TsFramer::hunt(std::size_t& pos)
{
    const std::size_t span = kSizes[1] * (kAcquireCount - 1) + 1; // bytes needed to test 204
    for (; pos < buf_.size(); ++pos) {
        if (buf_[pos] != kSyncByte) continue;
        bool needMore = false;
        for (std::size_t size : kSizes) {
            if (pos + size * (kAcquireCount - 1) >= buf_.size()) {
                needMore = true;
                break;
            }
            bool ok = true;
            for (int k = 1; k < kAcquireCount && ok; ++k)
                ok = buf_[pos + size * k] == kSyncByte;
            if (ok) {
                packetSize_ = size;
                return true;
            }
        }
        if (needMore && buf_.size() - pos < span) return false;
    }
    return false;
}

void TsFramer::push(std::span<const std::uint8_t> data)
{
    buf_.insert(buf_.end(), data.begin(), data.end());
    std::size_t pos = 0;

    while (true) {
        if (!locked_) {
            const std::size_t start = pos;
            const bool found = hunt(pos);
            bytesSkipped_ += pos - start;
            if (!found) break;
            locked_ = true;
            badRun_ = 0;
            listener_.onSyncAcquired(packetSize_);
        }

        if (buf_.size() - pos < packetSize_) break;

        if (buf_[pos] == kSyncByte) {
            badRun_ = 0;
            listener_.onPacket(std::span(buf_).subspan(pos, kTsPacketSize));
            pos += packetSize_;
        } else {
            listener_.onSyncByteError();
            if (++badRun_ >= kLossCount) {
                locked_ = false;
                listener_.onSyncLost();
                ++pos; // start hunting just past this corrupted packet start
            } else {
                // Still in sync: only the sync byte is damaged, the packet is in its
                // slot. Analyze it, or its PID would show a false CC error too.
                listener_.onPacket(std::span(buf_).subspan(pos, kTsPacketSize));
                pos += packetSize_;
            }
        }
    }

    buf_.erase(buf_.begin(), buf_.begin() + static_cast<std::ptrdiff_t>(pos));
}

} // namespace vid::core

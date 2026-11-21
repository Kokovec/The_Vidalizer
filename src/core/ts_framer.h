#pragma once

#include "core/types.h"

#include <span>
#include <vector>

namespace vid::core {

class FramerListener {
public:
    virtual ~FramerListener() = default;
    virtual void onPacket(std::span<const std::uint8_t> packet) = 0; // always 188 bytes
    virtual void onSyncAcquired(std::size_t packetSize) = 0;
    virtual void onSyncByteError() = 0;
    virtual void onSyncLost() = 0;
};

// Splits a raw byte stream into TS packets (188- or 204-byte), using the TR 101 290
// sync hysteresis: lock after 5 consecutive sync bytes, lose lock after 2 consecutive
// corrupted ones. A packet with a single bad sync byte while locked is still
// delivered (only its first byte is damaged); packets are dropped only once sync is lost.
class TsFramer {
public:
    static constexpr int kAcquireCount = 5;
    static constexpr int kLossCount = 2;

    explicit TsFramer(FramerListener& listener) : listener_(listener) {}

    void push(std::span<const std::uint8_t> data);
    void reset();

    bool locked() const { return locked_; }
    std::size_t packetSize() const { return packetSize_; }
    std::uint64_t bytesSkipped() const { return bytesSkipped_; } // discarded while hunting

private:
    bool hunt(std::size_t& pos);

    FramerListener& listener_;
    std::vector<std::uint8_t> buf_;
    bool locked_ = false;
    std::size_t packetSize_ = 0;
    int badRun_ = 0;
    std::uint64_t bytesSkipped_ = 0;
};

} // namespace vid::core

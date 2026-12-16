#pragma once

#include <cmath>
#include <cstdint>

namespace handheld::stamps {

constexpr uint64_t MessageLimitFloorMs = 10 * 60000ULL, MessageLimitCapMs = 30 * 60000ULL;

// How long one message or Offline Inbox stamp may search: about 8 times the board's mean time at
// the cost (so about 1 search in 3,000 reaches it), in whole minutes from 10 to 30. `rate` is the
// board's stamp attempts per second on the SHA engine.
inline uint64_t messageLimitMs(uint16_t costFp, uint32_t rate) {
    if (!rate) return MessageLimitCapMs;
    const double limitMs = 8.0 * std::exp2(costFp / 256.0) * 1000.0 / rate;
    if (limitMs >= double(MessageLimitCapMs)) return MessageLimitCapMs;
    const uint64_t rounded = uint64_t(std::llround(limitMs / 60000.0)) * 60000;
    return rounded < MessageLimitFloorMs ? MessageLimitFloorMs : rounded;
}

} // namespace handheld::stamps

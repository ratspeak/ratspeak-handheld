#pragma once

#include <cstdint>

namespace handheld {

// Coarse last-seen buckets, shared by both UIs and the node-list fingerprint:
// a peer re-announcing changes nothing until it moves into another bucket.
enum class PeerAge : uint8_t { JustNow, Minutes5, Minutes15, Minutes30, Hour1, Hours6, Day1, Unknown };

inline PeerAge peerAge(unsigned long lastSeen, unsigned long now) {
    if (!lastSeen || now < lastSeen) return PeerAge::Unknown;
    const unsigned long minutes = (now - lastSeen) / 60000;
    return minutes < 2 ? PeerAge::JustNow : minutes < 10 ? PeerAge::Minutes5 :
           minutes < 20 ? PeerAge::Minutes15 : minutes < 45 ? PeerAge::Minutes30 :
           minutes < 180 ? PeerAge::Hour1 : minutes < 720 ? PeerAge::Hours6 : PeerAge::Day1;
}

inline const char* peerAgeLabel(PeerAge age) {
    static constexpr const char* labels[] = {"just now", "5m", "15m", "30m", "1h", "6h", "1d+", "old"};
    return labels[uint8_t(age)];
}

} // namespace handheld

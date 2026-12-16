#pragma once

#include "config/BoardConfig.h"

// Every NVS namespace Ratspeak writes. The default nvs partition is shared under launchers
// (bmorcelli's Launcher keeps its settings, Wi-Fi networks and app registry there, other
// installed firmwares keep theirs), so a factory reset erases exactly these.
namespace handheld::nvs {

inline constexpr const char* GpsNamespace = "gps";
enum GpsKey { GpsEpoch, GpsLatitude, GpsLongitude, GpsAltitude, GpsKeyCount };
// "gps" is generic enough for another firmware to share: only these keys are ours.
inline constexpr const char* GpsKeys[GpsKeyCount + 1] = {"epoch", "lat_ud", "lon_ud", "alt_cm", nullptr};

struct Owned {
    const char* name;
    const char* const* keys; // null: the whole namespace
};
inline constexpr Owned Namespaces[] = {
    {NVS_NS_IDENTITY, nullptr},
    {NVS_NS_MSG, nullptr},
    {BOARD_BOOT_NAMESPACE, nullptr},
#ifdef NVS_NS_CFG
    {NVS_NS_CFG, nullptr}, // settings written by older firmware
#endif
    {GpsNamespace, GpsKeys},
};

// The Wi-Fi driver's own store. Ratspeak keeps credentials in its config and has run the driver
// with RAM storage since 2.3.0; earlier builds left them here.
inline constexpr const char* WifiDriverNamespace = "nvs.net80211";

} // namespace handheld::nvs

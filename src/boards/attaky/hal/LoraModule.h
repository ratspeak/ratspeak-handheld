#pragma once

#include <Arduino.h>
#include "config/BoardConfig.h"

// The LoRa expansion module is identified once at start-up, before anything
// talks to the radio. The two families need opposite clock settings, and the
// TCXO supply is only ever switched on for a module that identified as Pager.
namespace attaky {

enum class LoraModule : uint8_t { Standard, Pager };

struct LoraDetection {
    LoraModule module;
    uint8_t samples;
};

struct RadioSettings {
    bool tcxo;  // clock from a TCXO supplied by DIO3, rather than a crystal
    int rxen;   // host pin driving the receive side of the RF switch, or -1
};

// Read the identification strap now, without caching the answer.
LoraDetection sampleLoraModule();
// Identify the module on first use and keep the answer. The first call must
// come before the SD chip select is put to use.
LoraDetection loraDetection();
inline LoraModule loraModule() { return loraDetection().module; }
void reportLoraModule();

inline RadioSettings radioSettings(LoraModule module) {
    return module == LoraModule::Pager ? RadioSettings{true, LORA_PAGER_RXEN} : RadioSettings{false, -1};
}
inline bool isPager() { return loraModule() == LoraModule::Pager; }
// The microSD slot, buzzer and vibration motor exist on Pager modules only.
inline bool hasSdSlot() { return isPager(); }
inline bool hasAlerts() { return isPager(); }

}  // namespace attaky

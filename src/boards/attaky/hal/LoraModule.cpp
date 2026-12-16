#include "hal/LoraModule.h"

namespace {

// The Pager modules pull the SD chip select up through a resistor; on the
// standard module the line is not connected. Discharge the pin, release it and
// look again: a pull-up has it high within microseconds, while a floating pin
// is still low. No internal pull is involved, so the answer does not rest on a
// divider against the external resistor.
bool strapPulledUp() {
    digitalWrite(SD_CS, LOW);
    pinMode(SD_CS, OUTPUT);
    delayMicroseconds(200);
    pinMode(SD_CS, INPUT);
    delayMicroseconds(20);
    return digitalRead(SD_CS) == HIGH;
}

}  // namespace

attaky::LoraDetection attaky::sampleLoraModule() {
#if defined(ATTAKY_LORA_MODULE_OVERRIDE)
#if defined(ATTAKY_LORA_PROBE_ONLY)
#error "Probe-only builds require automatic module detection"
#endif
    static_assert(ATTAKY_LORA_MODULE_OVERRIDE == 1 || ATTAKY_LORA_MODULE_OVERRIDE == 2,
                  "Use 1 for standard or 2 for Pager");
    return {ATTAKY_LORA_MODULE_OVERRIDE == 2 ? LoraModule::Pager : LoraModule::Standard, 0};
#else
    // Every sample has to agree. A doubtful reading counts as the standard
    // module, for which the TCXO supply stays off.
    uint8_t samples = 0;
    for (unsigned index = 0; index < 3; ++index) {
        if (strapPulledUp()) samples |= 1u << index;
    }
    return {samples == 7 ? LoraModule::Pager : LoraModule::Standard, samples};
#endif
}

attaky::LoraDetection attaky::loraDetection() {
    static const LoraDetection detection = sampleLoraModule();
    return detection;
}

void attaky::reportLoraModule() {
    const auto detection = loraDetection();
    const char* name = detection.module == LoraModule::Pager ? "Pager family" : "standard";
#if defined(ATTAKY_LORA_MODULE_OVERRIDE)
    Serial.printf("[BOARD] LoRa module: %s (forced)\n", name);
#else
    const unsigned samples = detection.samples;
    Serial.printf("[BOARD] LoRa module: %s (IO39=%u%u%u)\n", name,
                  samples & 1, (samples >> 1) & 1, (samples >> 2) & 1);
#endif
}

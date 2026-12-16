#if defined(ATTAKY_LORA_PROBE_ONLY)
#include "config/Config.h"
#include "hal/LoraModule.h"
#include "hal/Power.h"
#include "hal/Vibration.h"

void setup() {
    ratspeakRetainComponentId(RATSPEAK_COMPONENT_ID(BOARD_COMPONENT_ID, "standalone"));
    Power::enablePeripherals();
    Serial.begin(SERIAL_BAUD);
    Serial.println("[BOARD] Probe only: radio and SD initialization disabled");
}

void loop() {
    attaky::reportLoraModule();
    for (unsigned tick = 0; tick < 100; ++tick) {
        vibration::loop();
        delay(20);
    }
}
#else
#include "runtime/LvglApplication.h"

void setup() { handheld::lvgl_application::setup(); }
void loop() { handheld::lvgl_application::loop(); }
#endif

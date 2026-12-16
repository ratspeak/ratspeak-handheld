#include "hal/Power.h"
#include "hal/BatteryGauge.h"
#include "hal/LoraModule.h"
#include "hal/Vibration.h"
#include <Wire.h>

void Power::enablePeripherals() {
    // Identify the LoRa module while the SD chip select is still untouched.
    const bool hasSd = attaky::hasSdSlot();

    // There is no switched peripheral rail. Park the chip selects and keep
    // the backlight dark until the first frame has been drawn.
    for (int cs : {LORA_CS, hasSd ? SD_CS : -1, TFT_CS}) {
        if (cs < 0) continue;
        digitalWrite(cs, HIGH);
        pinMode(cs, OUTPUT);
    }
    digitalWrite(TFT_BL, LOW); pinMode(TFT_BL, OUTPUT);

    // The vibration motor line floats until it is configured, and a floating
    // line runs the motor. Bring the bus up now rather than wait for the
    // application to do it, and park the line.
    Wire.begin(I2C_SDA, I2C_SCL);
    Wire.setClock(I2C_FREQUENCY);
    Wire.setTimeOut(20);
    vibration::park();
}

void Power::begin() {
    _lastActivity = millis();
    _state = ACTIVE;
    // This prints the gauge banner line.
    BatteryGauge::probe();
    Serial.println("[POWER] Power manager initialized");
}

// 0.0 V and -1 % mean that no power module gauge answered; the UI shows
// that as an unknown battery, not an empty one.
float Power::batteryVoltage() const { return BatteryGauge::voltage(); }
int Power::batteryPercent() const { return BatteryGauge::percent(); }
bool Power::isCharging() const { return BatteryGauge::charging(); }

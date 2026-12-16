#pragma once

#include <Arduino.h>

// Battery gauge probe chain for the expansion power modules: a MAX17048 fuel
// gauge, an INA226 monitor or an INA219 monitor, one module at a time.
// Detection order is MAX17048 (VERSION readback), then INA226 (die ID 0x2260),
// then INA219 (CONFIG 0x019F write/readback; bit 14 always reads back 0 on an
// INA219). The order tells apart chips that can share an address and keeps
// unrelated I2C parts out of the probe.
//
// The INA parts are monitors, not fuel gauges; their percent is a
// voltage-only Li-ion estimate. The modules are optional: no answer means
// "battery unknown" (0.0 V, percent -1), never a boot failure. While no gauge
// answers the chain is retried every 30 s, so a module stacked at runtime is
// picked up.
class BatteryGauge {
public:
    enum Kind { kNone, kMax17048, kIna226, kIna219 };

    // Run (or re-run while none answers) the probe chain. Self-throttled.
    static void probe();

    static bool present();
    static Kind kind();
    static const char* kindName();

    // Cell voltage in volts; 0.0 when no gauge answers.
    static float voltage();
    // 0..100, or -1 when no gauge answers.
    static int percent();
    // True while the cell is charging (signed rate with hysteresis).
    static bool charging();
};

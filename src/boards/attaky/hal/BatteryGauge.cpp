#include "hal/BatteryGauge.h"

#include <Wire.h>

// MAX17048 answers at 0x36. The INA226 module straps 0x40 first with a
// 10 mOhm shunt; the INA219 module straps 0x44 first with a 100 mOhm shunt.
// 0x45 covers the remaining strap variant.
namespace {

constexpr uint8_t kMax17048Addr = 0x36;
constexpr uint8_t kIna226Addrs[] = {0x40, 0x44, 0x45};
constexpr uint8_t kIna219Addrs[] = {0x44, 0x40, 0x45};

constexpr uint32_t kReprobeMs = 30000;  // the power module may be stacked later

constexpr uint8_t kMxRegVcell = 0x02;
constexpr uint8_t kMxRegSoc = 0x04;
constexpr uint8_t kMxRegVersion = 0x08;
constexpr uint8_t kMxRegCrate = 0x16;

// Shared INA registers; per-chip math below.
constexpr uint8_t kInaRegConfig = 0x00;
constexpr uint8_t kInaRegBusVoltage = 0x02;
constexpr uint8_t kInaRegCurrent = 0x04;
constexpr uint8_t kInaRegCalibration = 0x05;

// INA226 identity: the die-ID register must read 0x2260.
constexpr uint8_t kIna226RegDieId = 0xFF;
constexpr uint16_t kIna226DieId = 0x2260;

constexpr float kIna226ShuntOhm = 0.01f;
constexpr float kIna219ShuntOhm = 0.1f;

// Charge detection: charge rate for the fuel gauge, shunt current for the
// monitors, both with hysteresis.
constexpr float kMxChargeRateThrPctPerHr = 0.5f;
constexpr float kInaChargeCurrentThrMa = 10.0f;

BatteryGauge::Kind s_kind = BatteryGauge::kNone;
uint8_t s_addr = 0;
float s_currentLsbMa = 0.0f;  // mA per bit (INA parts only)
bool s_charging = false;
bool s_probed = false;
bool s_bannerDone = false;
uint32_t s_lastProbeMs = 0;

bool readReg16(uint8_t addr, uint8_t reg, uint16_t& out) {
    Wire.beginTransmission(addr);
    Wire.write(reg);
    if (Wire.endTransmission(false) != 0) return false;
    if (Wire.requestFrom(addr, uint8_t{2}) != 2) return false;
    const uint16_t hi = static_cast<uint16_t>(Wire.read());
    const uint16_t lo = static_cast<uint16_t>(Wire.read());
    out = static_cast<uint16_t>((hi << 8) | lo);
    return true;
}

bool writeReg16(uint8_t addr, uint8_t reg, uint16_t value) {
    Wire.beginTransmission(addr);
    Wire.write(reg);
    Wire.write(static_cast<uint8_t>(value >> 8));
    Wire.write(static_cast<uint8_t>(value & 0xFF));
    return Wire.endTransmission() == 0;
}

bool probeMax17048() {
    uint16_t version = 0;
    if (!readReg16(kMax17048Addr, kMxRegVersion, version)) return false;
    // 0x0000 and 0xFFFF mean no live chip.
    if (version == 0x0000 || version == 0xFFFF) return false;
    s_addr = kMax17048Addr;
    return true;
}

bool probeIna226At(uint8_t addr) {
    uint16_t die = 0;
    if (!readReg16(addr, kIna226RegDieId, die) || die != kIna226DieId) return false;
    // CAL = 0.00512 / (current_LSB * R), current_LSB = 1 mA.
    const float cal = 0.00512f / (0.001f * kIna226ShuntOhm);
    const uint16_t calReg = static_cast<uint16_t>(cal);
    if (!writeReg16(addr, kInaRegCalibration, calReg)) return false;
    s_addr = addr;
    s_currentLsbMa = 0.00512f / (static_cast<float>(calReg) * kIna226ShuntOhm) * 1000.0f;
    return true;
}

bool probeIna219At(uint8_t addr) {
    // CONFIG bit 14 always reads back 0 on an INA219, so write and compare
    // 0x019F. Only reached when the die-ID probe found no INA226 at this
    // address; an unrelated part sharing it rejects the write and ends the
    // probe safely.
    if (!writeReg16(addr, kInaRegConfig, 0x019F)) return false;
    uint16_t back = 0;
    if (!readReg16(addr, kInaRegConfig, back) || back != 0x019F) return false;
    // CAL = 0.04096 / (current_LSB * R), current_LSB = 1 mA.
    const float cal = 0.04096f / (0.001f * kIna219ShuntOhm);
    const uint16_t calReg = static_cast<uint16_t>(cal);
    if (!writeReg16(addr, kInaRegCalibration, calReg)) return false;
    s_addr = addr;
    s_currentLsbMa = 0.04096f / (static_cast<float>(calReg) * kIna219ShuntOhm) * 1000.0f;
    return true;
}

// Piecewise Li-ion open-circuit fit:
// 4.20 V = 100 %, 3.90 = 70, 3.70 = 40, 3.50 = 15, 3.30 = 3, 3.00 = 0.
float liionPercent(float v) {
    if (v >= 4.20f) return 100.0f;
    if (v <= 3.00f) return 0.0f;
    if (v >= 3.90f) return 70.0f + (v - 3.90f) / 0.30f * 30.0f;
    if (v >= 3.70f) return 40.0f + (v - 3.70f) / 0.20f * 30.0f;
    if (v >= 3.50f) return 15.0f + (v - 3.50f) / 0.20f * 25.0f;
    if (v >= 3.30f) return 3.0f + (v - 3.30f) / 0.20f * 12.0f;
    return (v - 3.00f) / 0.30f * 3.0f;
}

void runProbe() {
    const uint32_t now = millis();
    if (s_probed && s_kind != BatteryGauge::kNone) return;
    if (s_probed && (now - s_lastProbeMs) < kReprobeMs) return;
    s_lastProbeMs = now;
    s_probed = true;
    s_kind = BatteryGauge::kNone;
    s_addr = 0;
    s_currentLsbMa = 0.0f;

    if (probeMax17048()) {
        s_kind = BatteryGauge::kMax17048;
    } else {
        for (const uint8_t a : kIna226Addrs) {
            if (probeIna226At(a)) {
                s_kind = BatteryGauge::kIna226;
                break;
            }
        }
        if (s_kind == BatteryGauge::kNone) {
            for (const uint8_t a : kIna219Addrs) {
                if (probeIna219At(a)) {
                    s_kind = BatteryGauge::kIna219;
                    break;
                }
            }
        }
    }

    // One boot-time line covers the "no module stacked" case; later retries
    // stay quiet until a gauge answers.
    if (s_kind != BatteryGauge::kNone || !s_bannerDone) {
        if (s_kind == BatteryGauge::kNone) {
            Serial.println("[POWER] battery gauge: none");
        } else {
            Serial.printf("[POWER] battery gauge: %s @ 0x%02X\n", BatteryGauge::kindName(), s_addr);
        }
        s_bannerDone = true;
    }
}

}  // namespace

void BatteryGauge::probe() { runProbe(); }

bool BatteryGauge::present() {
    runProbe();
    return s_kind != kNone;
}

BatteryGauge::Kind BatteryGauge::kind() {
    runProbe();
    return s_kind;
}

const char* BatteryGauge::kindName() {
    switch (s_kind) {
        case kMax17048: return "MAX17048";
        case kIna226:   return "INA226";
        case kIna219:   return "INA219";
        default:        return "none";
    }
}

float BatteryGauge::voltage() {
    runProbe();
    if (s_kind == kNone) return 0.0f;
    uint16_t raw = 0;
    if (s_kind == kMax17048) {
        // 78.125 uV per LSB.
        if (!readReg16(s_addr, kMxRegVcell, raw)) return 0.0f;
        return raw * 0.000078125f;
    }
    if (!readReg16(s_addr, kInaRegBusVoltage, raw)) return 0.0f;
    if (s_kind == kIna226) {
        // Full 16-bit unsigned, 1.25 mV per LSB, no field shift.
        return raw * 0.00125f;
    }
    // INA219: bus voltage is bits [15:3], 4 mV per LSB.
    return static_cast<float>(((raw & 0xFFF8) >> 3) * 4) / 1000.0f;
}

int BatteryGauge::percent() {
    runProbe();
    if (s_kind == kNone) return -1;
    if (s_kind == kMax17048) {
        // State of charge: 16-bit, unit 1/256 %; round to the nearest percent.
        uint16_t raw = 0;
        if (!readReg16(s_addr, kMxRegSoc, raw)) return -1;
        const int pct = static_cast<int>((raw + 128U) / 256U);
        return pct > 100 ? 100 : pct;
    }
    const float v = voltage();
    if (v <= 0.0f) return -1;
    return static_cast<int>(liionPercent(v) + 0.5f);
}

bool BatteryGauge::charging() {
    runProbe();
    if (s_kind == kNone) return false;
    uint16_t raw = 0;
    if (s_kind == kMax17048) {
        // Charge rate: signed 16-bit, 0.208 %/hr per LSB.
        if (!readReg16(s_addr, kMxRegCrate, raw)) return s_charging;
        const float rate = static_cast<float>(static_cast<int16_t>(raw)) * 0.208f;
        if (rate > kMxChargeRateThrPctPerHr) s_charging = true;
        else if (rate < -kMxChargeRateThrPctPerHr) s_charging = false;
        return s_charging;
    }
    if (!readReg16(s_addr, kInaRegCurrent, raw)) return s_charging;
    const float ma = static_cast<float>(static_cast<int16_t>(raw)) * s_currentLsbMa;
    if (ma > kInaChargeCurrentThrMa) s_charging = true;
    else if (ma < -kInaChargeCurrentThrMa) s_charging = false;
    return s_charging;
}

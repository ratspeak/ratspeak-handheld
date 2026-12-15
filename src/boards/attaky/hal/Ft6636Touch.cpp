// FT6636 implementation of the shared TouchInput contract. The shared GT911
// source is left out of this board's build (see platformio.ini).
#include "hal/TouchInput.h"
#include "hal/Aw9523.h"
#include "hal/Vibration.h"

TouchInput* TouchInput::_instance = nullptr;

namespace {

constexpr uint8_t RegTouchStatus = 0x02;  // burst: status + first point
constexpr uint8_t RegControl = 0x86;      // 0 = stay in active scan
constexpr uint8_t RegActivePeriod = 0x88; // active-mode scan period
constexpr uint8_t RegVendor = 0xA8;

bool writeRegister(uint8_t address, uint8_t reg, uint8_t value) {
    Wire.beginTransmission(address);
    Wire.write(reg);
    Wire.write(value);
    return Wire.endTransmission() == 0;
}

bool readRegisters(uint8_t address, uint8_t reg, uint8_t* out, uint8_t length) {
    Wire.beginTransmission(address);
    Wire.write(reg);
    if (Wire.endTransmission(false) != 0) return false;
    if (Wire.requestFrom(address, length) != length) return false;
    for (uint8_t i = 0; i < length; ++i) out[i] = static_cast<uint8_t>(Wire.read());
    return true;
}

// The reset line is behind the Core expander rather than on a host GPIO.
void resetController() {
    const uint8_t pin = uint8_t(1u << TOUCH_RESET_AW9523_P1BIT);
    // Clear any boot-scan latch first. Without this the expander's power-on
    // state is not deterministic and the pulse sometimes never arrives.
    aw9523::write(CORE_AW9523_ADDR, aw9523::SoftReset, 0x00);
    delay(2);
    // The reset floats the vibration motor line again.
    vibration::park();
    bool ok = aw9523::setBits(CORE_AW9523_ADDR, aw9523::ModeP1, pin, true);    // GPIO, not LED driver
    ok &= aw9523::setBits(CORE_AW9523_ADDR, aw9523::ConfigP1, pin, false);     // output
    ok &= aw9523::setBits(CORE_AW9523_ADDR, aw9523::OutputP1, pin, false);     // assert (active low)
    if (ok) {
        delay(10);
        aw9523::setBits(CORE_AW9523_ADDR, aw9523::OutputP1, pin, true);        // release
    }
    // Controller boot. Without the expander the controller may still be
    // running from power-on, so the same window applies before probing.
    delay(300);
}

}  // namespace

bool TouchInput::begin() {
    _instance = this;
    _i2cAddress = TOUCH_I2C_ADDR_1;
    resetController();

    uint8_t vendor = 0;
    if (!readRegisters(_i2cAddress, RegVendor, &vendor, 1) || vendor == 0) {
        Serial.printf("[TOUCH] FT6636 not found at 0x%02X\n", _i2cAddress);
        _i2cAddress = 0;
        return false;
    }
    // Power-on defaults let the controller drop to monitor mode and report
    // slowly; keep it in active scan at about 120 Hz.
    writeRegister(_i2cAddress, RegControl, 0x00);
    writeRegister(_i2cAddress, RegActivePeriod, 0x06);
    Serial.printf("[TOUCH] FT6636 at 0x%02X (vendor 0x%02X), touch input registered\n", _i2cAddress, vendor);
    return true;
}

void TouchInput::update() {
    if (!_i2cAddress) return;
    uint8_t frame[5] = {};
    if (!readRegisters(_i2cAddress, RegTouchStatus, frame, sizeof(frame))) {
        // A failed read keeps the last state; only a long silence lifts it.
        if (_touched && millis() - _lastFrame >= STALE_MS) _touched = false;
        return;
    }
    _lastFrame = millis();
    const uint8_t fingers = frame[0] & 0x0F;
    const uint8_t event = uint8_t(frame[1] >> 6);  // 1 = lift-up
    if (fingers < 1 || fingers > 2 || event == 1) {
        _touched = false;
        return;
    }

    // The controller reports portrait 240x320 in its own frame. Map into the
    // landscape frame the display uses; this must track TFT_ROTATION.
    const int16_t panelX = int16_t(((frame[1] & 0x0F) << 8) | frame[2]);
    const int16_t panelY = int16_t(((frame[3] & 0x0F) << 8) | frame[4]);
#if TFT_ROTATION == 3
    int16_t x = int16_t(TFT_WIDTH - 1 - panelY);
    int16_t y = panelX;
#elif TFT_ROTATION == 1
    int16_t x = panelY;
    int16_t y = int16_t(TFT_HEIGHT - 1 - panelX);
#else
#error "Touch mapping is defined for landscape rotations 1 and 3 only"
#endif
    _x = constrain(x, 0, TFT_WIDTH - 1);
    _y = constrain(y, 0, TFT_HEIGHT - 1);
    _touched = true;
}

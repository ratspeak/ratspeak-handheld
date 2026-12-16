#pragma once

#include "config/BoardConfig.h"
#include "hal/Aw9523.h"

class MessageLed {
public:
    void begin() {
        if (_failed) return;
        if (!aw9523::write(CORE_AW9523_ADDR, BlueDim, 0) ||
            !aw9523::setBits(CORE_AW9523_ADDR, aw9523::ModeP1, BlueMask, false)) {
            disable();
            return;
        }
        _ready = true;
        _lit = _active = false;
    }

    void update(bool incoming) {
        if (!_ready) return;
        const uint32_t now = millis();
        if (incoming && !_active) {
            _started = now;
            _active = true;
        }
        if (!_active) return;
        const uint32_t step = (now - _started) / StepMs;
        if (step >= 5) _active = false;
        set(_active && step % 2 == 0);
    }

    void stop() {
        _active = false;
        set(false);
    }

    bool available() const { return _ready; }

private:
    static constexpr uint8_t BlueMask = 1u << 2;
    static constexpr uint8_t BlueDim = 0x22;
    static constexpr uint8_t Brightness = 0x30;
    static constexpr uint32_t StepMs = 200;
    uint32_t _started = 0;
    bool _ready = false, _failed = false, _active = false, _lit = false;

    void disable() {
        _ready = false;
        _failed = true;
        Serial.println("[ALERT] Blue LED disabled after I2C error");
    }

    void set(bool on) {
        if (!_ready || on == _lit) return;
        if (!aw9523::write(CORE_AW9523_ADDR, BlueDim, on ? Brightness : 0)) {
            disable();
            return;
        }
        _lit = on;
    }
};

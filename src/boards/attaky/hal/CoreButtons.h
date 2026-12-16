#pragma once

#include <Arduino.h>
#include "config/BoardConfig.h"
#include "hal/Aw9523.h"

// D-pad, SELECT and POWER keys on the Core expander, port 0, all active low.
class CoreButtons {
public:
    static constexpr uint8_t Down = 0x01;    // P0_0
    static constexpr uint8_t Left = 0x02;    // P0_1
    static constexpr uint8_t Select = 0x04;  // P0_2
    static constexpr uint8_t Right = 0x08;   // P0_3
    static constexpr uint8_t Up = 0x10;      // P0_4
    static constexpr uint8_t Power = 0x80;   // P0_7
    static constexpr uint8_t Arrows = Down | Left | Right | Up;

    // Call after the touch controller reset: that reset clears this expander's
    // mode and direction registers.
    void begin() {
        // The expander powers up as a constant-current LED driver, where the
        // input latch follows the output stage instead of the pin.
        _ready = aw9523::setBits(CORE_AW9523_ADDR, aw9523::ModeP0, 0xFF, true) &&
                 aw9523::setBits(CORE_AW9523_ADDR, aw9523::ConfigP0, 0xFF, true);
        if (!_ready) Serial.println("[INPUT] Core keys unavailable");
    }

    // Sample the keys. A failed read keeps the previous state.
    void poll() {
        _previous = _held;
        if (!_ready) { begin(); return; }
        uint8_t port = 0xFF;
        if (!aw9523::read(CORE_AW9523_ADDR, aw9523::InputP0, port)) return;
        _held = uint8_t(~port);
        // A key already down at the first sample, such as POWER still held
        // from switching on, is not a press.
        if (!_primed) { _previous = _held; _primed = true; }
    }

    bool held(uint8_t key) const { return _held & key; }
    uint8_t pressed() const { return uint8_t(_held & ~_previous); }
    uint8_t released() const { return uint8_t(~_held & _previous); }

private:
    bool _ready = false, _primed = false;
    uint8_t _held = 0, _previous = 0;
};

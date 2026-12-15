#pragma once

#include <Arduino.h>
#include <Wire.h>
#include "config/BoardConfig.h"
#include "input/KeyEvent.h"

// 48-key QWERTY whose scanning is split electrically across two AW9523
// expanders: one 5x5 half each. The host scans the matrix itself.
class Keyboard {
public:
    bool begin();
    // Scan the matrix and hand over at most one queued key.
    void update();
    // Scan only: keys stay queued while the UI cannot accept them.
    void scan();
    // Drop queued keys; a key that is still held is not reported again.
    void discardPending();

    InputMode getMode() const { return _mode; }
    void setMode(InputMode mode) { _mode = mode; }

    bool hasEvent() const { return _hasEvent; }
    const KeyEvent& getEvent() const { return _event; }
    bool present() const { return _present[0] || _present[1]; }

    // This keyboard has no backlight.
    bool setBacklightBrightness(uint8_t) { return false; }
    bool backlightOn() { return false; }
    bool backlightOff() { return false; }
    bool backlightIsLit() const { return false; }

private:
    struct Queued { uint8_t key; bool shift; };

    bool initHalf(uint8_t address);
    void probeHalves(uint32_t now);
    bool anyColumnLow();
    void scanHalf(uint8_t address, uint8_t columns[5]);
    void push(uint8_t key, bool shift);

    InputMode _mode = InputMode::Navigation;
    KeyEvent _event{};
    bool _hasEvent = false;
    bool _present[2] = {false, false};
    uint8_t _misses[2]{};
    bool _active = false;
    // Debounced state, the raw sample waiting to confirm it, and the state
    // already turned into key events.
    uint8_t _stable[2][5];
    uint8_t _pending[2][5];
    uint8_t _emitted[2][5];
    Queued _queue[8]{};
    uint8_t _head = 0, _count = 0;
    uint32_t _lastScan = 0, _lastFullScan = 0, _lastProbe = 0;
};

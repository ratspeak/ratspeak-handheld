#pragma once

#include "hal/Keyboard.h"
#include "hal/TouchInput.h"
#include "hal/Power.h"
#include "hal/CoreButtons.h"

// Keyboard matrix, Core D-pad / SELECT / POWER keys and the touch panel.
// Two retained Core keys plus LVGL's six stay within the eight-event ceiling;
// keyboard keys wait in the keyboard's own queue.
class InputManager {
public:
    void begin(Keyboard* kb, TouchInput* touch);
    void setPowerMgr(Power* power) { _power = power; }
    void update(bool dispatchReady = true);
    bool hasKeyEvent() const { return _hasKey; }
    const KeyEvent& getKeyEvent() const { return _event; }
    bool hadActivity() const { return _activity; }
    bool hadStrongActivity() const { return _strongActivity; }
    bool hadLongPress() const { return _longPress; }
    // A touch poll this pass that LVGL must read: contact, or its release.
    bool hadTouchSample() const { return _touchSample; }

private:
    void pollCoreKeys(bool screenOn, uint32_t now);
    void queueCoreKey(const KeyEvent& event);

    Keyboard* _kb = nullptr;
    TouchInput* _touch = nullptr;
    Power* _power = nullptr;
    CoreButtons _buttons;
    KeyEvent _pending[2]{}, _event{};
    uint8_t _head = 0, _count = 0;
    bool _hasKey = false, _activity = false, _strongActivity = false;
    bool _longPress = false, _touchSample = false;
    bool _selectFired = false, _selectFromScreenOn = false;
    bool _powerFromScreenOn = false, _powerArmed = false;
    uint32_t _lastCorePoll = 0, _lastTouchPoll = 0, _selectStarted = 0, _powerStarted = 0;
};

#include "input/InputManager.h"

namespace {
constexpr uint32_t CorePollMs = 20;
constexpr uint32_t TouchPollMs = 20;
// SELECT held this long is the screen's hold action, as a trackball hold is.
constexpr uint32_t SelectHoldMs = 1200;
// POWER released within this time toggles the display. A longer press is the
// power controller's hardware on/off and is left alone.
constexpr uint32_t PowerShortPressMs = 1000;
}  // namespace

void InputManager::begin(Keyboard* kb, TouchInput* touch) {
    _kb = kb;
    _touch = touch;
    // After the touch controller reset, which clears the Core expander setup.
    _buttons.begin();
}

void InputManager::queueCoreKey(const KeyEvent& event) {
    if (_count < 2) _pending[(_head + _count++) % 2] = event;
}

void InputManager::pollCoreKeys(bool screenOn, uint32_t now) {
    if (now - _lastCorePoll < CorePollMs) return;
    _lastCorePoll = now;
    _buttons.poll();
    const uint8_t pressed = _buttons.pressed();
    const uint8_t released = _buttons.released();

    if (pressed & CoreButtons::Power) {
        _powerStarted = now;
        _powerFromScreenOn = screenOn;
        _powerArmed = true;
    }
    if (released & CoreButtons::Power) {
        // Only a press seen from its start counts; see CoreButtons::poll().
        if (_powerArmed && now - _powerStarted < PowerShortPressMs) {
            if (!_powerFromScreenOn) _activity = _strongActivity = true;
            else if (_power && screenOn) _power->forceScreenOff();
        }
        _powerArmed = false;
        return;
    }

    if (pressed & (CoreButtons::Arrows | CoreButtons::Select)) _activity = _strongActivity = true;
    if (!screenOn) {
        // The press that wakes the display is not also an action.
        _head = _count = 0;
        _selectFired = true;
        return;
    }

    if (pressed & CoreButtons::Arrows) {
        KeyEvent event{};
        if (pressed & CoreButtons::Up) event.up = true;
        else if (pressed & CoreButtons::Down) event.down = true;
        else if (pressed & CoreButtons::Left) event.left = true;
        else event.right = true;
        queueCoreKey(event);
    }

    if (pressed & CoreButtons::Select) {
        _selectStarted = now;
        _selectFired = false;
        _selectFromScreenOn = true;
    } else if (_buttons.held(CoreButtons::Select)) {
        if (!_selectFired && _selectFromScreenOn && now - _selectStarted >= SelectHoldMs) {
            _selectFired = true;
            _longPress = _activity = _strongActivity = true;
            _head = _count = 0;
        }
    }
    if (released & CoreButtons::Select) {
        if (!_selectFired && _selectFromScreenOn) {
            KeyEvent event{};
            event.enter = true;
            event.character = '\n';
            queueCoreKey(event);
            _activity = _strongActivity = true;
        }
        _selectFromScreenOn = false;
    }
}

void InputManager::update(bool dispatchReady) {
    _hasKey = _activity = _strongActivity = _longPress = _touchSample = false;
    const bool screenOn = !_power || _power->isScreenOn();
    const uint32_t now = millis();

    pollCoreKeys(screenOn, now);

    if (_kb) {
        if (!screenOn) {
            // A key pressed while the display is off wakes it and is consumed.
            _kb->update();
            if (_kb->hasEvent()) {
                _activity = _strongActivity = true;
                _kb->discardPending();
            }
        } else if (_longPress) {
            _kb->discardPending();
        } else if (dispatchReady && !_count) {
            _kb->update();
            if (_kb->hasEvent()) {
                _event = _kb->getEvent();
                _hasKey = _activity = _strongActivity = true;
            }
        } else {
            _kb->scan();
        }
    }

    if (!_hasKey && screenOn && dispatchReady && !_longPress && _count) {
        _event = _pending[_head];
        _head = (_head + 1) % 2;
        --_count;
        _hasKey = _activity = _strongActivity = true;
    }

    // Keep polling while the display is off so LVGL can reject a touch held
    // across sleep until a fresh press.
    if (_touch && now - _lastTouchPoll >= TouchPollMs) {
        _lastTouchPoll = now;
        const bool wasTouched = _touch->isTouched();
        _touch->update();
        const bool touched = _touch->isTouched();
        _touchSample = screenOn && (wasTouched || touched);
        if (touched && (screenOn || (TOUCH_WAKES_SCREEN && !wasTouched))) _activity = _strongActivity = true;
    }
}

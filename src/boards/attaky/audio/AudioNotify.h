#pragma once

#include <Arduino.h>
#include <atomic>
#include "hal/MessageLed.h"

// The Core LED is independent of the Pager buzzer and motor.
class AudioNotify {
public:
    void begin();
    void end();
    void playMessage() { requestMessage(); }
    void playAnnounce() { requestMessage(); }
    void playError() { requestMessage(); }
    void playBoot();
    // Safe from packet callbacks: the alert starts on the next loop().
    void requestMessage() { _pending.store(true); }
    void loop();
    void setEnabled(bool enabled) { _enabled = enabled; if (!enabled) silence(); }
    bool isEnabled() const { return _enabled; }
    bool ledAvailable() const { return _led.available(); }
    void setVolume(uint8_t volume) { _volume = volume > 100 ? 100 : volume; }
    uint8_t volume() const { return _volume; }

private:
    struct Note { uint16_t frequency, duration; };
    enum class Sound : uint8_t { None, Message, BootPending, Boot };

    void tone(uint16_t frequency, uint8_t level = 100);
    void silence();
    void updateSound();
    bool advance(const Note* notes, size_t count, uint32_t elapsed);

    std::atomic<bool> _pending{false};
    MessageLed _led;
    bool _messageQueued = false;
    Sound _sound = Sound::None;
    bool _enabled = true, _ready = false;
    uint8_t _volume = 80;
    uint32_t _started = 0;
    uint16_t _frequency = 0;
    uint8_t _duty = 0;
};

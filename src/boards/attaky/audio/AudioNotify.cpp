#include "audio/AudioNotify.h"
#include "config/BoardConfig.h"
#include "hal/LoraModule.h"
#include "hal/Vibration.h"

namespace {

// Channel 4 has a timer of its own; the display backlight owns channel 0.
constexpr uint8_t BuzzerChannel = 4;
// The buzzer is rated at 4 kHz and is loudest near it.
constexpr uint16_t AlertHz = 4000;

// Fade each note in and out so a late UI poll does not click.
uint8_t noteLevel(uint32_t elapsed, uint32_t duration) {
    constexpr uint32_t fadeMs = 15;
    if (elapsed >= duration) return 0;
    const uint32_t remaining = duration - elapsed;
    if (elapsed < fadeMs) return elapsed * 100 / fadeMs;
    if (remaining < fadeMs) return remaining * 100 / fadeMs;
    return 100;
}

// Two pulses with a short gap read as a tap rather than a continuous buzz.
constexpr uint16_t MessagePulses[] = {180, 120, 180};

}  // namespace

void AudioNotify::begin() {
    _led.begin();
    Serial.printf("[ALERT] Blue LED=%d pager=%d enabled=%d volume=%u\n",
                  _led.available(), attaky::hasAlerts(), _enabled, unsigned(_volume));
    if (!attaky::hasAlerts()) return;
    ledcSetup(BuzzerChannel, AlertHz, 8);
    ledcAttachPin(BUZZER_PIN, BuzzerChannel);
    ledcWrite(BuzzerChannel, 0);
    _ready = true;
    end();
}

void AudioNotify::tone(uint16_t frequency, uint8_t level) {
    if (!_ready) return;
    const uint8_t duty = frequency ? uint32_t(_volume) * level * 127 / 10000 : 0;
    if (frequency && frequency != _frequency) {
        // A late UI poll can skip a gap; never retune a sounding timer.
        if (_duty) ledcWrite(BuzzerChannel, 0);
        ledcSetup(BuzzerChannel, frequency, 8);
        // A timer reconfiguration may change duty; always write it below.
        ledcWrite(BuzzerChannel, duty);
    } else if (duty != _duty) {
        ledcWrite(BuzzerChannel, duty);
    }
    if (frequency) _frequency = frequency;
    _duty = duty;
}

// Play the note that covers `elapsed`. False once the sequence has finished.
bool AudioNotify::advance(const Note* notes, size_t count, uint32_t elapsed) {
    for (size_t i = 0; i < count; ++i) {
        if (elapsed < notes[i].duration) {
            tone(notes[i].frequency, _sound == Sound::Message ? 100 : noteLevel(elapsed, notes[i].duration));
            return true;
        }
        elapsed -= notes[i].duration;
    }
    tone(0);
    return false;
}

void AudioNotify::silence() {
    tone(0);
    vibration::stop();
    _sound = Sound::None;
    _messageQueued = false;
}

void AudioNotify::end() {
    silence();
    _led.stop();
    _pending.store(false);
}

void AudioNotify::playBoot() {
    if (!_ready || !_enabled || !_volume) return;
    // Start on the next UI loop so remaining setup cannot stretch a note.
    // No vibration here: the motor is not run while the device is starting.
    _sound = Sound::BootPending;
}

void AudioNotify::loop() {
    // Always: this finishes a pattern, or repeats a failed stop, even after
    // alerts have been switched off.
    vibration::loop();
    const bool incoming = _pending.exchange(false);
    if (_ready && _enabled) {
        if (incoming) _messageQueued = true;
        updateSound();
    }
    _led.update(incoming);
}

void AudioNotify::updateSound() {
    // An ascending triad for start-up; two beeps for a message.
    static constexpr Note bootNotes[] = {{2637, 90}, {0, 25}, {3322, 90}, {0, 25}, {3951, 120}};
    static constexpr Note messageNotes[] = {
        {AlertHz, MessagePulses[0]}, {0, MessagePulses[1]}, {AlertHz, MessagePulses[2]}
    };

    const uint32_t now = millis();
    if (_sound == Sound::BootPending) {
        _started = now;
        _sound = Sound::Boot;
    }
    if (_sound == Sound::Boot) {
        if (!advance(bootNotes, sizeof(bootNotes) / sizeof(bootNotes[0]), now - _started)) _sound = Sound::None;
    } else if (_sound == Sound::Message) {
        if (!advance(messageNotes, sizeof(messageNotes) / sizeof(messageNotes[0]), now - _started)) _sound = Sound::None;
    }
    // Coalesce alerts and wait for the current sound to finish.
    if (_sound == Sound::None && _messageQueued) {
        _messageQueued = false;
        _started = now;
        _sound = Sound::Message;
        Serial.printf("[ALERT] Starting two pulses, volume=%u\n", unsigned(_volume));
        vibration::play(MessagePulses, sizeof(MessagePulses) / sizeof(MessagePulses[0]));
        advance(messageNotes, sizeof(messageNotes) / sizeof(messageNotes[0]), 0);
    }
}

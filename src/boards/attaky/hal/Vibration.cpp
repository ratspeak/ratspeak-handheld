#include "hal/Vibration.h"
#include "hal/Aw9523.h"
#include "config/BoardConfig.h"

namespace {

constexpr uint8_t Pin = uint8_t(1u << VIBRATION_AW9523_P1BIT);

const uint16_t* s_steps = nullptr;
uint8_t s_count = 0, s_index = 0;
uint32_t s_stepStarted = 0;
bool s_driven = false;       // last level the expander acknowledged
bool s_stopPending = false;  // an "off" write failed and must be repeated
bool s_parkPending = false;

bool drive(bool on) {
    if (!aw9523::setBits(CORE_AW9523_ADDR, aw9523::OutputP1, Pin, on)) return false;
    s_driven = on;
    return true;
}

}  // namespace

bool vibration::park() {
    // Order matters: the level is written before the pin becomes an output,
    // so it drives low from its first cycle instead of whatever the output
    // register happened to hold.
    s_steps = nullptr;
    s_parkPending = true;
    if (!aw9523::setBits(CORE_AW9523_ADDR, aw9523::ModeP1, Pin, true) ||
        !aw9523::setBits(CORE_AW9523_ADDR, aw9523::OutputP1, Pin, false) ||
        !aw9523::setBits(CORE_AW9523_ADDR, aw9523::ConfigP1, Pin, false)) return false;
    s_parkPending = s_stopPending = s_driven = false;
    return true;
}

void vibration::play(const uint16_t* steps, uint8_t count) {
    if (!steps || !count || s_parkPending) return;
    if (!drive(true) && !drive(true)) {
        Serial.println("[ALERT] Motor start failed");
        stop();
        return;
    }
    s_steps = steps;
    s_count = count;
    s_index = 0;
    s_stepStarted = millis();
    s_stopPending = false;
}

void vibration::stop() {
    if (!s_steps && !s_driven && !s_stopPending) return;
    s_steps = nullptr;
    s_count = s_index = 0;
    // A failed "off" write would leave the motor running; loop() repeats it.
    s_stopPending = !drive(false);
}

void vibration::loop() {
    if (s_parkPending) {
        park();
        return;
    }
    if (s_stopPending) {
        s_stopPending = !drive(false);
        return;
    }
    if (!s_steps || millis() - s_stepStarted < s_steps[s_index]) return;
    if (s_index + 1 >= s_count) {
        stop();
        return;
    }
    // Even steps are "on". A failed write is retried on the next pass.
    if (!drive(((s_index + 1) % 2) == 0)) return;
    ++s_index;
    s_stepStarted = millis();
}

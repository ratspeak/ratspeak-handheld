#pragma once

#include <Arduino.h>

// Vibration motor on the LoRa Pager modules. Its driver input hangs off the
// Core expander (port 1, active high) rather than a host GPIO. On a module
// without a motor the line is not connected and all of this is inert.
namespace vibration {

// Drive the line low and make it an output. Call as early as the bus allows
// and again after every expander reset; safe to repeat.
bool park();
// Start a pattern of alternating on/off durations in ms, beginning with "on".
// The array must outlive the pattern.
void play(const uint16_t* steps, uint8_t count);
void stop();
// Advance the running pattern. Call from the task that owns the I2C bus.
void loop();

}  // namespace vibration

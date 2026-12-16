#pragma once

#include <Arduino.h>
#include <Wire.h>

// Minimal AW9523 register access shared by the keyboard halves, the Core
// expander keys and the touch reset line.
namespace aw9523 {

constexpr uint8_t InputP0 = 0x00;
constexpr uint8_t OutputP0 = 0x02;
constexpr uint8_t OutputP1 = 0x03;
constexpr uint8_t ConfigP0 = 0x04;
constexpr uint8_t ConfigP1 = 0x05;
constexpr uint8_t ModeP0 = 0x12;
constexpr uint8_t ModeP1 = 0x13;
constexpr uint8_t SoftReset = 0x7F;

inline bool write(uint8_t address, uint8_t reg, uint8_t value) {
    Wire.beginTransmission(address);
    Wire.write(reg);
    Wire.write(value);
    return Wire.endTransmission() == 0;
}

inline bool read(uint8_t address, uint8_t reg, uint8_t& value) {
    Wire.beginTransmission(address);
    Wire.write(reg);
    if (Wire.endTransmission(false) != 0) return false;
    if (Wire.requestFrom(address, uint8_t{1}) != 1 || !Wire.available()) return false;
    value = static_cast<uint8_t>(Wire.read());
    return true;
}

// One expander carries unrelated functions on neighbouring pins, so single
// pins are changed read-modify-write. A whole byte written blind would also
// retarget the lines that belong to another driver.
inline bool setBits(uint8_t address, uint8_t reg, uint8_t mask, bool set) {
    uint8_t current = 0;
    if (!read(address, reg, current)) return false;
    const uint8_t next = set ? uint8_t(current | mask) : uint8_t(current & ~mask);
    return next == current || write(address, reg, next);
}

}  // namespace aw9523

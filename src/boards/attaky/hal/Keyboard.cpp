#include "hal/Keyboard.h"
#include "hal/Aw9523.h"
#include <cstring>

// Per half, P0[0:4] are the columns (inputs with external pull-ups, LOW =
// pressed) and P1[0:4] the rows (outputs, driven LOW to select). P1[5:7] drive
// a status LED that is kept off.
namespace {

constexpr uint8_t Halves[2] = {KB_AW9523_ADDR_L, KB_AW9523_ADDR_R};
constexpr uint8_t Released = 0x1F;
// All rows LOW with the LED off: any pressed key pulls its column LOW.
constexpr uint8_t RowsIdle = 0xE0;
// Exactly one row LOW at a time, LED kept off.
constexpr uint8_t RowSelect[5] = {0xFE, 0xFD, 0xFB, 0xF7, 0xEF};

constexpr uint32_t ScanIntervalMs = 10;
// An idle matrix is checked with one read per half. A full scan still runs at
// this interval, so a missed idle check costs latency and never a key.
constexpr uint32_t FullScanIntervalMs = 100;
constexpr uint32_t ProbeIntervalMs = 2000;
// Settle time after a row is driven LOW. Too short and the read lands before
// the line has pulled down, which looks like contact bounce.
constexpr uint32_t RowSettleUs = 300;

constexpr uint8_t None = 0x00;   // unpopulated position, or nothing bound
constexpr uint8_t Shift = 0x01;  // never emitted; read live to shift letters
constexpr uint8_t Backspace = 0x08;
constexpr uint8_t Tab = 0x09;
constexpr uint8_t Enter = 0x0D;

constexpr uint8_t KeymapLeft[5][5] = {
    {'1', '2', '3', '4', '5'},
    {'q', 'w', 'e', 'r', 't'},
    {'a', 's', 'd', 'f', 'g'},
    {Shift, 'z', 'x', 'c', 'v'},
    {None, Tab, None, ',', ' '},
};
constexpr uint8_t KeymapRight[5][5] = {
    {'6', '7', '8', '9', '0'},
    {'y', 'u', 'i', 'o', 'p'},
    {'h', 'j', 'k', 'l', Backspace},
    {'b', 'n', 'm', None, Enter},
    {None, '.', None, '#', None},
};
constexpr uint8_t ShiftHalf = 0, ShiftRow = 3, ShiftColumn = 0;

}  // namespace

bool Keyboard::initHalf(uint8_t address) {
    bool ok = aw9523::write(address, aw9523::SoftReset, 0x00);  // clears any boot-scan latch
    delay(2);
    // Both ports are plain GPIO, not constant-current LED drivers.
    ok &= aw9523::write(address, aw9523::ModeP0, 0xFF);
    ok &= aw9523::write(address, aw9523::ModeP1, 0xFF);
    ok &= aw9523::write(address, aw9523::ConfigP0, 0xFF);  // columns in
    ok &= aw9523::write(address, aw9523::ConfigP1, 0x00);  // rows out
    ok &= aw9523::write(address, aw9523::OutputP0, 0x00);
    ok &= aw9523::write(address, aw9523::OutputP1, RowsIdle);
    return ok;
}

bool Keyboard::begin() {
    _mode = InputMode::Navigation;
    _hasEvent = false;
    _head = _count = 0;
    memset(_misses, 0, sizeof(_misses));
    memset(_stable, Released, sizeof(_stable));
    memset(_pending, Released, sizeof(_pending));
    memset(_emitted, Released, sizeof(_emitted));

    // The aggregated interrupt line is not used; the matrix is polled.
    pinMode(KB_INT, INPUT_PULLUP);

    for (int half = 0; half < 2; ++half) _present[half] = initHalf(Halves[half]);
    _lastProbe = millis();
    if (!present()) {
        // Report what is on the bus so a missing module can be told apart
        // from a wiring or address problem.
        Serial.print("[KEYBOARD] No keyboard halves answered; bus holds:");
        for (uint8_t address = 0x08; address < 0x78; ++address) {
            Wire.beginTransmission(address);
            if (Wire.endTransmission() == 0) Serial.printf(" 0x%02X", address);
        }
        Serial.println();
        return false;
    }
    Serial.printf("[KEYBOARD] Matrix ready (left=%d right=%d)\n", _present[0], _present[1]);
    return true;
}

void Keyboard::probeHalves(uint32_t now) {
    if (now - _lastProbe < ProbeIntervalMs) return;
    _lastProbe = now;
    for (int half = 0; half < 2; ++half) {
        if (_present[half]) {
            uint8_t columns;
            if (aw9523::read(Halves[half], aw9523::InputP0, columns)) {
                _misses[half] = 0;
            } else if (++_misses[half] >= 2) {
                _present[half] = false;
                if (!present()) discardPending();
                Serial.printf("[KEYBOARD] Half 0x%02X offline\n", Halves[half]);
            }
            continue;
        }
        if (!initHalf(Halves[half])) continue;
        _misses[half] = 0;
        _present[half] = true;
        Serial.printf("[KEYBOARD] Half 0x%02X answered\n", Halves[half]);
    }
}

bool Keyboard::anyColumnLow() {
    for (int half = 0; half < 2; ++half) {
        if (!_present[half]) continue;
        uint8_t columns = Released;
        if (aw9523::read(Halves[half], aw9523::InputP0, columns) && (columns & Released) != Released) return true;
    }
    return false;
}

void Keyboard::scanHalf(uint8_t address, uint8_t columns[5]) {
    for (uint8_t row = 0; row < 5; ++row) {
        aw9523::write(address, aw9523::OutputP1, RowSelect[row]);
        delayMicroseconds(RowSettleUs);
        // A bus error reads as "all released", so a glitch cannot make a key.
        uint8_t value = Released;
        columns[row] = aw9523::read(address, aw9523::InputP0, value) ? uint8_t(value & Released) : Released;
    }
    aw9523::write(address, aw9523::OutputP1, RowsIdle);
}

void Keyboard::push(uint8_t key, bool shift) {
    if (_count >= sizeof(_queue) / sizeof(_queue[0])) return;
    _queue[(_head + _count) % (sizeof(_queue) / sizeof(_queue[0]))] = {key, shift};
    ++_count;
}

void Keyboard::scan() {
    const uint32_t now = millis();
    if (now - _lastScan < ScanIntervalMs) return;
    _lastScan = now;
    probeHalves(now);
    if (!present()) return;

    if (!_active && now - _lastFullScan < FullScanIntervalMs && !anyColumnLow()) return;
    _lastFullScan = now;

    // Read both halves before emitting anything: Shift lives on the left half
    // and may be held together with a letter on the right.
    uint8_t sample[2][5];
    memset(sample, Released, sizeof(sample));
    for (int half = 0; half < 2; ++half) {
        if (_present[half]) scanHalf(Halves[half], sample[half]);
    }

    // Confirm each row against the previous sample before believing it, so a
    // bouncing contact cannot produce several presses.
    _active = false;
    for (int half = 0; half < 2; ++half) {
        for (int row = 0; row < 5; ++row) {
            if (sample[half][row] == _pending[half][row]) _stable[half][row] = sample[half][row];
            _pending[half][row] = sample[half][row];
            if (sample[half][row] != Released || _stable[half][row] != Released) _active = true;
        }
    }

    const bool shift = !(_stable[ShiftHalf][ShiftRow] & (1u << ShiftColumn));
    for (int half = 0; half < 2; ++half) {
        for (int row = 0; row < 5; ++row) {
            const uint8_t pressed = uint8_t(~_stable[half][row] & _emitted[half][row] & Released);
            _emitted[half][row] = _stable[half][row];
            for (int column = 0; pressed && column < 5; ++column) {
                if (!(pressed & (1u << column))) continue;
                const uint8_t key = half == 0 ? KeymapLeft[row][column] : KeymapRight[row][column];
                if (key != None && key != Shift) push(key, shift);
            }
        }
    }
}

void Keyboard::update() {
    scan();
    _hasEvent = false;
    if (!_count) return;
    const Queued queued = _queue[_head];
    _head = (_head + 1) % (sizeof(_queue) / sizeof(_queue[0]));
    --_count;

    uint8_t key = queued.key;
    if (queued.shift && key >= 'a' && key <= 'z') key = uint8_t(key - 0x20);
    _event = {};
    _event.shift = queued.shift;
    if (key == Enter) {
        _event.enter = true;
        _event.character = '\n';
    } else if (key == Backspace) {
        _event.del = true;
        _event.character = 0x08;
    } else if (key == Tab) {
        _event.tab = true;
    } else if (key == ' ') {
        _event.space = true;
        _event.character = ' ';
    } else if (key >= 0x20 && key <= 0x7E) {
        _event.character = static_cast<char>(key);
    }
    _hasEvent = true;
}

void Keyboard::discardPending() {
    // Held keys are already recorded as emitted, so only a new press reports.
    _head = _count = 0;
    _hasEvent = false;
}

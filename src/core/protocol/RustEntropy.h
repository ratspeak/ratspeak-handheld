#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <esp_system.h>
#ifdef ARDUINO
#include <freertos/FreeRTOS.h>
#include <bootloader_random.h>
#else
#include <mutex>
#endif

// Every key, nonce, seed and IV the firmware hands to Rust comes from here; Rust generates no
// randomness. esp_random() is only guaranteed random while Wi-Fi or Bluetooth runs or inside a
// bootloader_random_enable() window, and Wi-Fi can be off, so a ChaCha20 generator is keyed once
// in that window at boot (seedAtBoot, before any ADC, Wi-Fi or Bluetooth use: the window borrows
// the SAR ADC) and mixes esp_random() into every request. Each request rekeys the generator
// from its own output first (fast key erasure), so earlier output cannot be recovered from the
// state. Never use fixed values on-device; fixed entropy is vectors-only.
namespace RustEntropy {

enum class Source : uint8_t { None, BootWindow, Late };

namespace detail {
inline uint32_t rotl(uint32_t v, int c) { return (v << c) | (v >> (32 - c)); }
inline void quarter(uint32_t* x, int a, int b, int c, int d) {
    x[a] += x[b]; x[d] = rotl(x[d] ^ x[a], 16);
    x[c] += x[d]; x[b] = rotl(x[b] ^ x[c], 12);
    x[a] += x[b]; x[d] = rotl(x[d] ^ x[a], 8);
    x[c] += x[d]; x[b] = rotl(x[b] ^ x[c], 7);
}
inline void wipe(void* bytes, size_t count) {
    volatile uint8_t* p = static_cast<uint8_t*>(bytes);
    while (count--) *p++ = 0;
}
}  // namespace detail

// RFC 8439 ChaCha20 block: 32-byte key, 32-bit block counter, 12-byte nonce.
inline void chacha20Block(const uint8_t key[32], uint32_t counter, const uint8_t nonce[12], uint8_t out[64]) {
    uint32_t state[16] = {0x61707865, 0x3320646e, 0x79622d32, 0x6b206574};
    for (int i = 0; i < 8; ++i) memcpy(&state[4 + i], key + 4 * i, 4);
    state[12] = counter;
    for (int i = 0; i < 3; ++i) memcpy(&state[13 + i], nonce + 4 * i, 4);
    uint32_t x[16];
    memcpy(x, state, sizeof x);
    for (int round = 0; round < 10; ++round) {
        detail::quarter(x, 0, 4, 8, 12); detail::quarter(x, 1, 5, 9, 13);
        detail::quarter(x, 2, 6, 10, 14); detail::quarter(x, 3, 7, 11, 15);
        detail::quarter(x, 0, 5, 10, 15); detail::quarter(x, 1, 6, 11, 12);
        detail::quarter(x, 2, 7, 8, 13); detail::quarter(x, 3, 4, 9, 14);
    }
    for (int i = 0; i < 16; ++i) {
        const uint32_t word = x[i] + state[i];
        memcpy(out + 4 * i, &word, 4);
    }
    detail::wipe(x, sizeof x);
    detail::wipe(state, sizeof state);
}

class Generator {
public:
    // Fold entropy into the key: each 32-byte chunk is XORed in, then the key is replaced by
    // the first half of a ChaCha20 block under it.
    void absorb(const uint8_t* bytes, size_t length) {
        static const uint8_t zero[12] = {};
        uint8_t block[64];
        for (size_t done = 0; done < length; done += 32) {
            for (size_t i = 0; i < 32 && done + i < length; ++i) _key[i] ^= bytes[done + i];
            chacha20Block(_key, 0, zero, block);
            memcpy(_key, block, 32);
        }
        detail::wipe(block, sizeof block);
    }
    // One request of at most 32 bytes per call: block 0 under the old key becomes the new key
    // and the output; the nonce carries fresh esp_random() words.
    void generate(uint8_t* out, size_t length, const uint8_t nonce[12]) {
        uint8_t block[64];
        chacha20Block(_key, 0, nonce, block);
        memcpy(_key, block, 32);
        memcpy(out, block + 32, length);
        detail::wipe(block, sizeof block);
    }
private:
    uint8_t _key[32] = {};
};

namespace detail {
inline Generator generator;
inline volatile Source source = Source::None;
#ifdef ARDUINO
inline portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;
struct Guard {
    Guard() { portENTER_CRITICAL(&lock); }
    ~Guard() { portEXIT_CRITICAL(&lock); }
};
#else
inline std::mutex lock;
struct Guard {
    Guard() { lock.lock(); }
    ~Guard() { lock.unlock(); }
};
#endif
// Read outside the lock: esp_random() paces itself while the radio is off.
inline void absorbRandomWords(unsigned words) {
    uint8_t buffer[32];
    for (unsigned i = 0; i < words; i += 8) {
        for (unsigned j = 0; j < 8; ++j) {
            const uint32_t r = esp_random();
            memcpy(buffer + 4 * j, &r, 4);
        }
        Guard guard;
        generator.absorb(buffer, sizeof buffer);
    }
    wipe(buffer, sizeof buffer);
}
}  // namespace detail

// Call first in setup(), before any ADC, Wi-Fi or Bluetooth use.
inline void seedAtBoot() {
#ifdef ARDUINO
    bootloader_random_enable();
#endif
    detail::absorbRandomWords(256); // 8,192 bits, far above the 256-bit key
    detail::source = Source::BootWindow;
#ifdef ARDUINO
    bootloader_random_disable();
#endif
}

inline Source source() { return detail::source; }

inline void fill(uint8_t* buf, size_t len) {
    if (detail::source == Source::None) {
        // Not seeded at boot (a host build or a missing call): never output unmixed state.
        detail::absorbRandomWords(256);
        detail::source = Source::Late;
    }
    for (size_t done = 0; done < len; done += 32) {
        uint8_t nonce[12];
        for (int i = 0; i < 3; ++i) {
            const uint32_t r = esp_random();
            memcpy(nonce + 4 * i, &r, 4);
        }
        {
            detail::Guard guard;
            detail::generator.generate(buf + done, len - done < 32 ? len - done : 32, nonce);
        }
        detail::wipe(nonce, sizeof nonce);
    }
}

// The seed source and a sanity check of the output, for the boot log; never the bytes.
inline const char* selfTest() {
    uint8_t a[32], b[32];
    fill(a, sizeof a);
    fill(b, sizeof b);
    bool zero = true;
    for (uint8_t byte : a) zero &= byte == 0;
    const bool ok = !zero && memcmp(a, b, sizeof a) != 0;
    detail::wipe(a, sizeof a);
    detail::wipe(b, sizeof b);
    if (!ok) return "self-test FAILED";
    return source() == Source::BootWindow ? "seeded in the boot entropy window, self-test ok"
                                          : "seeded late, without the boot entropy window, self-test ok";
}

}  // namespace RustEntropy

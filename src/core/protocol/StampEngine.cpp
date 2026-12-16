#include "protocol/RustStampWork.h"
#ifdef ARDUINO
#include <esp_attr.h>
#include <esp_cpu.h>
#include <hal/sha_ll.h>
#include <sha/sha_dma.h>
#else
#define IRAM_ATTR
#define DRAM_ATTR
#endif

namespace {
// Software SHA-256 that runs from internal RAM: flash-resident hashing stalls on cache refills
// that compete with PSRAM traffic on the LVGL boards. The padding block of a 64-byte message
// is constant, so its message schedule is computed once.
DRAM_ATTR const uint32_t K[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
// Message schedule of the padding block of a 64-byte message (0x80, zeros, bit length 512).
DRAM_ATTR const uint32_t PaddingSchedule[64] = {
    0x80000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
    0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000000, 0x00000200,
    0x80000000, 0x01400000, 0x00205000, 0x00005088, 0x22000800, 0x22550014, 0x05089742, 0xa0000020,
    0x5a880000, 0x005c9400, 0x0016d49d, 0xfa801f00, 0xd33225d0, 0x11675959, 0xf6e6bfda, 0xb30c1549,
    0x08b2b050, 0x9d7c4c27, 0x0ce2a393, 0x88e6e1ea, 0xa52b4335, 0x67a16f49, 0xd732016f, 0x4eeb2e91,
    0x5dbf55e5, 0x8eee2335, 0xe2bc5ec2, 0xa83f4394, 0x45ad78f7, 0x36f3d0cd, 0xd99c05e8, 0xb0511dc7,
    0x69bc7ac4, 0xbd11375b, 0xe3ba71e5, 0x3b209ff2, 0x18feee17, 0xe25ad9e7, 0x13375046, 0x0515089d,
    0x4f0d0f04, 0x2627484e, 0x310128d2, 0xc668b434, 0x420841cc, 0x62d311b8, 0xe59ba771, 0x85a7a484};

inline uint32_t rotr(uint32_t x, int n) { return (x >> n) | (x << (32 - n)); }

IRAM_ATTR void schedule(const uint8_t* block, uint32_t* w) {
    for (int i = 0; i < 16; ++i)
        w[i] = uint32_t(block[4 * i]) << 24 | uint32_t(block[4 * i + 1]) << 16 | uint32_t(block[4 * i + 2]) << 8 |
            block[4 * i + 3];
    for (int i = 16; i < 64; ++i) {
        const uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
        const uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
}

IRAM_ATTR void compress(uint32_t* state, const uint32_t* w) {
    uint32_t a = state[0], b = state[1], c = state[2], d = state[3];
    uint32_t e = state[4], f = state[5], g = state[6], h = state[7];
    for (int i = 0; i < 64; ++i) {
        const uint32_t t1 = h + (rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25)) + ((e & f) ^ (~e & g)) + K[i] + w[i];
        const uint32_t t2 = (rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
        h = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
    }
    state[0] += a; state[1] += b; state[2] += c; state[3] += d;
    state[4] += e; state[5] += f; state[6] += g; state[7] += h;
}
} // namespace

IRAM_ATTR void RustStampWork::internalHash(const uint8_t* data, size_t length, uint8_t* digest) {
    uint32_t state[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                         0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    uint32_t w[64];
    size_t done = 0;
    for (; length - done >= 64; done += 64) {
        schedule(data + done, w);
        compress(state, w);
    }
    uint8_t block[64] = {};
    if (length == 64) {
        compress(state, PaddingSchedule);
    } else {
        const size_t tail = length - done;
        memcpy(block, data + done, tail);
        block[tail] = 0x80;
        if (tail >= 56) {
            schedule(block, w);
            compress(state, w);
            memset(block, 0, sizeof block);
        }
        const uint64_t bits = uint64_t(length) * 8;
        for (int i = 0; i < 8; ++i) block[63 - i] = uint8_t(bits >> (8 * i));
        schedule(block, w);
        compress(state, w);
    }
    for (int i = 0; i < 8; ++i) {
        digest[4 * i] = uint8_t(state[i] >> 24); digest[4 * i + 1] = uint8_t(state[i] >> 16);
        digest[4 * i + 2] = uint8_t(state[i] >> 8); digest[4 * i + 3] = uint8_t(state[i]);
    }
}

#ifdef ARDUINO

namespace {
// The padding block of a 64-byte message (material || nonce) is constant.
alignas(4) DRAM_ATTR const uint8_t Pad64[64] = {0x80, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0x02, 0x00};

IRAM_ATTR void engineBlock(const uint8_t* bytes, bool first) {
    alignas(4) uint32_t words[16];
    memcpy(words, bytes, sizeof words);
    while (sha_ll_busy()) {}
    sha_ll_fill_text_block(words, 16);
    if (first) sha_ll_start_block(SHA2_256);
    else sha_ll_continue_block(SHA2_256);
}
} // namespace

// From internal RAM through the register-level interface: the caller holds the engine for
// the whole slice, so each hash is only text-register writes, start/continue and the digest read.
IRAM_ATTR void RustStampWork::engineHash(const uint8_t* data, size_t length, uint8_t* digest) {
    size_t done = 0;
    bool first = true;
    for (; length - done >= 64; done += 64, first = false) engineBlock(data + done, first);
    if (length == 64) {
        engineBlock(Pad64, false);
    } else {
        alignas(4) uint8_t block[64] = {};
        const size_t tail = length - done;
        memcpy(block, data + done, tail);
        block[tail] = 0x80;
        if (tail >= 56) {
            engineBlock(block, first);
            first = false;
            memset(block, 0, sizeof block);
        }
        const uint64_t bits = uint64_t(length) * 8;
        for (int i = 0; i < 8; ++i) block[63 - i] = uint8_t(bits >> (8 * i));
        engineBlock(block, first);
    }
    while (sha_ll_busy()) {}
    alignas(4) uint32_t state[8];
    for (int i = 0; i < 8; ++i) state[i] = REG_READ(SHA_H_BASE + 4 * i);
    memcpy(digest, state, sizeof state);
}

IRAM_ATTR void RustStampWork::engineCycles(uint32_t count, uint32_t& perHash, uint32_t& perBlock) {
    alignas(4) uint8_t block[64] = {1};
    uint8_t digest[32];
    esp_sha_acquire_hardware();
    uint32_t start = esp_cpu_get_ccount();
    for (uint32_t i = 0; i < count; ++i) { block[63] = uint8_t(i); engineHash(block, 64, digest); }
    perHash = (esp_cpu_get_ccount() - start) / count;
    start = esp_cpu_get_ccount();
    for (uint32_t i = 0; i < count; ++i) { engineBlock(block, true); while (sha_ll_busy()) {} }
    perBlock = (esp_cpu_get_ccount() - start) / count;
    esp_sha_release_hardware();
}
#endif

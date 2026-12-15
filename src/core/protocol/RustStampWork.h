#pragma once

#include <Arduino.h>
#include <atomic>
#include <new>
#include "protocol/RustEntropy.h"
#include "ratspeak_protocol.h"
#include "runtime/ResourceBudget.h"
#ifdef ARDUINO
#include <esp_freertos_hooks.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <hal/sha_hal.h>
#include <sha/sha_dma.h>
#endif

// Measurable switch for the ESP32-S3 SHA engine on message stamps; board timings decide it.
#ifndef RATSPEAK_STAMP_HW_SHA
#define RATSPEAK_STAMP_HW_SHA 0
#endif

// A job owns all its inputs. Only the worker touches its Rust handle, and the
// protocol owner receives the result after publication. Cancellation can drop
// the caller's reference even while a slice is running.
class RustStampWork {
public:
    enum class State : uint8_t { Idle, Searching, Complete, Exhausted, Cancelled, Failed };
    enum class Kind : uint8_t { Recipient, Propagation, Destination, Link };
    static constexpr uint16_t MaxCostFp = RS_HANDHELD_STAMP_COST_MAX_FP;
    // Provisional bound on one message or Offline Inbox stamp; board timings set it.
    static constexpr uint64_t MessageLimitMs = 600000;
    RustStampWork() = default;
    ~RustStampWork() { reset(); }
    RustStampWork(const RustStampWork&) = delete;
    RustStampWork& operator=(const RustStampWork&) = delete;

    bool start(const uint8_t material[32], uint8_t kind, uint16_t costFp, uint64_t now) {
        return startMessage(material, kind, costFp, now, hardwareSha());
    }
    // `hardware` selects the SHA engine for this job (the timing bench sets it explicitly).
    bool startMessage(const uint8_t material[32], uint8_t kind, uint16_t costFp, uint64_t now,
                      bool hardware) {
        if (_job || !material || kind > 1 || costFp > MaxCostFp) return false;
        if (costFp == 0) {
            reset(); _state = State::Complete; return true;
        }
        uint8_t seed[32]; RustEntropy::fill(seed, sizeof seed);
        const bool admitted = submit(material, 32, seed, Kind(kind), costFp, now, hardware);
        wipe(seed, sizeof seed);
        if (admitted) _limitMs = MessageLimitMs;
        return admitted;
    }
    bool startDestination(const uint8_t material[90], uint16_t costFp, uint64_t now) {
        uint8_t seed[32]; RustEntropy::fill(seed, sizeof seed);
        const bool admitted = submit(material, 90, seed, Kind::Destination, costFp, now, false);
        wipe(seed, sizeof seed);
        return admitted;
    }
    bool startLink(const uint8_t destination[16], const uint8_t edSeed[32], uint16_t costFp, uint64_t now) {
        return submit(destination, 16, edSeed, Kind::Link, costFp, now, false);
    }
    void poll(uint64_t now) {
        if (!_job) return;
#ifdef ARDUINO
        kick(now);
#else
        _job->step();
#endif
        const auto state = _job->state.load(std::memory_order_acquire);
        if (state == State::Searching) {
            const auto slices = _job->slices.load(std::memory_order_relaxed);
            if (slices != _lastSlice) {
                _lastSlice = slices;
                _lastActive = now;
            } else if (now - _lastActive >= StallMs) {
                Serial.println("[STAMP] worker stalled");
                reset(); _state = State::Failed;
                return;
            }
            if (_limitMs && now - _startedMs >= _limitMs) {
                const uint64_t ms = now - _startedMs;
                Serial.printf("[STAMP] stopped at the time limit, cost=%u/256 attempts=%lu elapsed=%lums rate=%lu/s sha=%s\n",
                              unsigned(_cost), (unsigned long)attempts(), (unsigned long)ms,
                              (unsigned long)(uint64_t(attempts()) * 1000 / ms), _job->hardware ? "hw" : "sw");
                reset(); _state = State::Failed;
            }
            return;
        }
        _state = state;
        _progress = _job->progress;
        _maxSliceUs = _job->maxSliceUs;
        _hardware = _job->hardware;
        _elapsedMs = now - _startedMs;
        _job->release(); _job = nullptr;
    }
    void cancel() {
        if (!_job) return;
        reset(); _state = State::Cancelled;
    }
    void reset() {
        if (_job) {
            _job->cancelled.store(true, std::memory_order_relaxed);
            _job->release(); _job = nullptr;
        }
        wipe(_progress.stamp, sizeof _progress.stamp);
        _progress = {}; _state = State::Idle; _maxSliceUs = 0;
        _lastActive = 0; _lastSlice = 0; _startedMs = 0; _elapsedMs = 0; _limitMs = 0;
        _cost = 0; _hardware = false;
    }
    bool busy() const { return _job != nullptr; }
    State state() const { return _state; }
    const rs_handheld_stamp_progress_t& progress() const { return _progress; }
    uint32_t maxSliceUs() const { return _maxSliceUs; }
    // Owner-side reads; the worker publishes attempts once per slice.
    uint64_t startedMs() const { return _startedMs; }
    uint64_t elapsedMs() const { return _elapsedMs; }
    uint16_t costFp() const { return _cost; }
    bool usedHardware() const { return _hardware; }
    uint32_t attempts() const {
        return _job ? _job->published.load(std::memory_order_relaxed) : uint32_t(_progress.attempts);
    }
    // The work record of a finished search: attempts, elapsed time, rate and slice.
    void logReady(const char* what) const {
        const uint64_t attempts = _progress.attempts;
        if (!attempts) return;
        const uint64_t ms = _elapsedMs ? _elapsedMs : 1;
        Serial.printf("[STAMP] %s ready, cost=%u/256 attempts=%llu elapsed=%lums rate=%lu/s slice=%luus sha=%s\n",
                      what, unsigned(_cost), (unsigned long long)attempts, (unsigned long)_elapsedMs,
                      (unsigned long)(attempts * 1000 / ms), (unsigned long)_maxSliceUs, _hardware ? "hw" : "sw");
    }
    static bool hardwareSha() { return _hardwareSha.load(std::memory_order_relaxed); }
    static void setHardwareSha(bool on) { _hardwareSha.store(on, std::memory_order_relaxed); }
private:
    static constexpr uint64_t StallMs = 120000;
    static void wipe(uint8_t* bytes, size_t count) {
        volatile uint8_t* p = bytes;
        while (count--) *p++ = 0;
    }
#ifdef ARDUINO
    // One SHA-256 of `material || nonce` on the engine: the message block, then the
    // constant padding block of a 64-byte message. Callers hold the engine for the slice.
    static void engineBlock(const uint8_t* block, uint8_t* digest) {
        alignas(4) static constexpr uint8_t Padding[64] = {0x80, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
            0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
            0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0x02, 0x00};
        alignas(4) uint8_t words[64];
        memcpy(words, block, sizeof words);
        sha_hal_hash_block(SHA2_256, words, 16, true);
        sha_hal_hash_block(SHA2_256, Padding, 16, false);
        alignas(4) uint8_t state[32];
        sha_hal_read_digest(SHA2_256, state);
        memcpy(digest, state, sizeof state);
    }
#endif
    struct Job {
        std::atomic<unsigned> refs{1};
        std::atomic<bool> cancelled{false};
        std::atomic<State> state{State::Searching};
        std::atomic<uint32_t> slices{0}, published{0};
        rs_handheld_stamp_t* message = nullptr;
        rs_handheld_network_stamp_t* network = nullptr;
        rs_handheld_stamp_progress_t progress{};
        uint8_t material[90] = {}, seed[32] = {};
        uint32_t maxSliceUs = 0, slice = 0;
        uint16_t cost = 0;
        Kind kind = Kind::Recipient;
        bool hardware = false;

        ~Job() {
            rs_handheld_stamp_destroy(message);
            rs_handheld_network_stamp_destroy(network);
            wipe(seed, sizeof seed);
            wipe(progress.stamp, sizeof progress.stamp);
        }
        void release() {
            if (refs.fetch_sub(1, std::memory_order_acq_rel) == 1) delete this;
        }
        bool foreground() const { return kind != Kind::Destination; }
        bool create() {
            if (kind == Kind::Recipient || kind == Kind::Propagation) {
#ifdef ARDUINO
                const rs_handheld_sha256_block_fn hash = hardware ? engineBlock : nullptr;
#else
                const rs_handheld_sha256_block_fn hash = nullptr;
#endif
                slice = 256;
                return rs_handheld_stamp_create(material, cost, seed, hash, &message) == RS_HANDHELD_OK;
            }
            // An X25519 candidate costs far more than a hash.
            slice = kind == Kind::Link ? 2 : 256;
            return rs_handheld_network_stamp_create(kind == Kind::Link, material, cost, seed, &network) ==
                RS_HANDHELD_OK;
        }
        uint32_t maxSlice() const {
            return message ? RS_HANDHELD_STAMP_STEP_MAX : kind == Kind::Link ? 8 : 1024;
        }
        bool step() {
            if (cancelled.load(std::memory_order_relaxed)) return finish(State::Cancelled);
            if (!message && !network) {
                const bool created = create();
                // A Link search keeps its Ed25519 seed for the request; others only seed the search.
                wipe(seed, sizeof seed);
                if (!created) return finish(State::Failed);
            }
#ifdef ARDUINO
            const uint32_t began = micros();
            if (message && hardware) esp_sha_acquire_hardware();
#endif
            const auto status = message
                ? rs_handheld_stamp_step(message, slice, &progress)
                : rs_handheld_network_stamp_step(network, slice, RustEntropy::fill, &progress);
#ifdef ARDUINO
            if (message && hardware) esp_sha_release_hardware();
            const uint32_t elapsed = uint32_t(micros() - began);
            if (elapsed > maxSliceUs) maxSliceUs = elapsed;
            // Slices of roughly 4-16 ms: long enough to amortize the yield, short enough to stop.
            if (elapsed < 4000 && slice < maxSlice()) slice *= 2;
            else if (elapsed > 16000 && slice > 1) slice /= 2;
#endif
            if (status == RS_HANDHELD_ERR_INTERNAL && message && hardware) {
                // The engine disagreed with software: stamp in software from here on.
                Serial.println("[STAMP] SHA engine result refused; using software");
                _hardwareSha.store(false, std::memory_order_relaxed);
                rs_handheld_stamp_destroy(message); message = nullptr; hardware = false;
                RustEntropy::fill(seed, sizeof seed);
                return false;
            }
            if (status != RS_HANDHELD_OK) return finish(State::Failed);
            published.store(progress.attempts > UINT32_MAX ? UINT32_MAX : uint32_t(progress.attempts),
                            std::memory_order_relaxed);
            if (progress.state == 2) return finish(State::Complete);
            if (progress.state == 3) return finish(State::Exhausted);
            if (progress.state == 4) return finish(State::Cancelled);
            slices.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        bool finish(State value) {
            state.store(value, std::memory_order_release);
            return true;
        }
    };

    bool submit(const uint8_t* material, size_t length, const uint8_t seed[32], Kind kind,
                uint16_t cost, uint64_t now, bool hardware) {
        if (_job || !material || !seed) return false;
#ifdef ARDUINO
        kick(now);
        if (!_running.load(std::memory_order_acquire)) return false;
#endif
        auto* job = new (std::nothrow) Job;
        if (!job) return false;
        memcpy(job->material, material, length);
        memcpy(job->seed, seed, sizeof job->seed);
        job->kind = kind; job->cost = cost; job->hardware = hardware;
#ifdef ARDUINO
        job->refs.store(2, std::memory_order_relaxed);
        bool queued = false;
        for (auto& slot : _jobs) {
            Job* empty = nullptr;
            if (slot.compare_exchange_strong(empty, job, std::memory_order_release)) {
                queued = true; break;
            }
        }
        if (!queued) { delete job; return false; }
        kick(now);
#endif
        reset(); _job = job; _state = State::Searching;
        _lastActive = _startedMs = now; _cost = cost;
        return true;
    }

    inline static std::atomic<bool> _hardwareSha{RATSPEAK_STAMP_HW_SHA != 0};
#ifdef ARDUINO
    // All protocol clients share one task and queue. The worker does no I/O
    // other than entropy and yields to the radio/service and idle tasks after every slice.
    inline static std::atomic<Job*> _jobs[6]{};
    inline static std::atomic<bool> _running{false};
    inline static uint64_t _retryAt = 0; // protocol owner only
    // Core 0's idle task feeds the task watchdog, and the service task shares this priority:
    // together they can starve it, so the worker sleeps whenever idle has not run for 250 ms.
    static constexpr TickType_t IdleGapTicks = pdMS_TO_TICKS(250);
    inline static std::atomic<TickType_t> _idleSeen{0};
    inline static bool _idleHooked = false;
    static bool noteIdle() {
        _idleSeen.store(xTaskGetTickCount(), std::memory_order_relaxed);
        return true;
    }
    static void yieldToIdle() {
        vTaskDelay(1);
        while (_idleHooked &&
               xTaskGetTickCount() - _idleSeen.load(std::memory_order_relaxed) > IdleGapTicks)
            vTaskDelay(pdMS_TO_TICKS(10));
    }
    static void kick(uint64_t now) {
        if (_running.load(std::memory_order_acquire) || now < _retryAt) return;
        constexpr uint32_t caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
        constexpr size_t stack = handheld::ResourceBudget::StampWorkerStack;
        using Budget = handheld::ResourceBudget;
#ifdef RSCARDPUTER
        constexpr size_t floor = Budget::CardInternalFree;
#else
        constexpr size_t floor = Budget::LargeInternalFree;
#endif
        _retryAt = now + 1000;
        if (heap_caps_get_free_size(caps) < floor + stack + 1024 ||
            heap_caps_get_largest_free_block(caps) < stack + 1024) return;
        bool idle = false;
        if (!_running.compare_exchange_strong(idle, true)) return;
        if (!_idleHooked) {
            _idleSeen.store(xTaskGetTickCount(), std::memory_order_relaxed);
            _idleHooked = esp_register_freertos_idle_hook_for_cpu(noteIdle, 0) == ESP_OK;
        }
        if (xTaskCreatePinnedToCore(run, "ratspeak-stamp", stack, nullptr, 1, nullptr, 0) != pdPASS)
            _running.store(false, std::memory_order_release);
    }
    static void run(void*) {
        uint32_t idleSince = millis();
        while (true) {
            // Message and Link stamps hold up something a person is waiting for; background
            // destination mining waits while any of them is queued.
            bool busy = false, foreground = false;
            for (auto& slot : _jobs) {
                const auto* job = slot.load(std::memory_order_acquire);
                foreground |= job && job->foreground();
            }
            for (auto& slot : _jobs) {
                auto* job = slot.load(std::memory_order_acquire);
                if (!job) continue;
                busy = true;
                if (foreground && !job->foreground() && !job->cancelled.load(std::memory_order_relaxed)) {
                    job->slices.fetch_add(1, std::memory_order_relaxed); // waiting, not stalled
                    continue;
                }
                if (job->step()) {
                    slot.store(nullptr, std::memory_order_release);
                    job->release();
                }
                yieldToIdle();
            }
            if (busy) idleSince = millis();
            else if (uint32_t(millis() - idleSince) >= 15000) break;
            else vTaskDelay(1);
        }
        _running.store(false, std::memory_order_release);
        vTaskDelete(nullptr);
    }
#endif
    Job* _job = nullptr;
    rs_handheld_stamp_progress_t _progress{};
    uint64_t _lastActive = 0, _startedMs = 0, _elapsedMs = 0, _limitMs = 0;
    uint32_t _lastSlice = 0, _maxSliceUs = 0;
    uint16_t _cost = 0;
    State _state = State::Idle;
    bool _hardware = false;
};
static_assert(sizeof(RustStampWork) <= handheld::ResourceBudget::StampOwner,
              "Stamp result handle exceeds its retained budget");

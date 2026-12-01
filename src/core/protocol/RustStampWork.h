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
#endif

// A job owns all its inputs. Only the worker touches its Rust handle, and the
// protocol owner receives the result after publication. Cancellation can drop
// the caller's reference even while a slice is running.
class RustStampWork {
public:
    enum class State : uint8_t { Idle, Preparing, Searching, Complete, Exhausted,
                                 Cancelled, Failed };
    static constexpr uint16_t MaxCostFp = RS_HANDHELD_STAMP_COST_MAX_FP;
    RustStampWork() = default;
    ~RustStampWork() { reset(); }
    RustStampWork(const RustStampWork&) = delete;
    RustStampWork& operator=(const RustStampWork&) = delete;

    bool start(const uint8_t material[32], uint8_t kind, uint16_t costFp, uint64_t now) {
        if (_job || !material || kind > 1 || costFp > MaxCostFp) return false;
        if (costFp == 0) {
            reset(); _state = State::Complete; return true;
        }
        uint8_t seed[32]; RustEntropy::fill(seed, sizeof seed);
        const bool admitted = submit(material, 32, seed, Kind(kind), costFp, now);
        wipe(seed, sizeof seed);
        return admitted;
    }
    bool startDestination(const uint8_t material[90], uint16_t costFp, uint64_t now) {
        uint8_t seed[32]; RustEntropy::fill(seed, sizeof seed);
        const bool admitted = submit(material, 90, seed, Kind::Destination, costFp, now);
        wipe(seed, sizeof seed);
        return admitted;
    }
    bool startLink(const uint8_t destination[16], const uint8_t edSeed[32], uint16_t costFp, uint64_t now) {
        return submit(destination, 16, edSeed, Kind::Link, costFp, now);
    }
    void poll(uint64_t now) {
        if (!_job) return;
#ifdef ARDUINO
        kick(now);
#else
        _job->step();
#endif
        const auto state = _job->state.load(std::memory_order_acquire);
        if (state == State::Preparing || state == State::Searching) {
            _state = state;
            const auto slices = _job->slices.load(std::memory_order_relaxed);
            if (slices != _lastSlice) {
                _lastSlice = slices;
                _lastActive = now;
            } else if (now - _lastActive >= StallMs) {
                Serial.println("[STAMP] worker stalled");
                reset(); _state = State::Failed;
            }
            return;
        }
        _state = state;
        _progress = _job->progress;
        _maxSliceUs = _job->maxSliceUs;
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
        _lastActive = 0; _lastSlice = 0;
    }
    bool busy() const { return _job != nullptr; }
    State state() const { return _state; }
    const rs_handheld_stamp_progress_t& progress() const { return _progress; }
    uint32_t maxSliceUs() const { return _maxSliceUs; }
private:
    static constexpr uint64_t StallMs = 120000;
    enum class Kind : uint8_t { Recipient, Propagation, Destination, Link };
    static void wipe(uint8_t* bytes, size_t count) {
        volatile uint8_t* p = bytes;
        while (count--) *p++ = 0;
    }
    struct Job {
        std::atomic<unsigned> refs{1};
        std::atomic<bool> cancelled{false};
        std::atomic<State> state{State::Preparing};
        std::atomic<uint32_t> slices{0};
        rs_handheld_stamp_t* message = nullptr;
        rs_handheld_network_stamp_t* network = nullptr;
        rs_handheld_stamp_progress_t progress{};
        uint8_t material[90] = {}, seed[32] = {};
        uint32_t maxSliceUs = 0;
        uint16_t cost = 0;
        Kind kind = Kind::Recipient;

        ~Job() {
            rs_handheld_stamp_destroy(message);
            rs_handheld_network_stamp_destroy(network);
            wipe(seed, sizeof seed);
            wipe(progress.stamp, sizeof progress.stamp);
        }
        void release() {
            if (refs.fetch_sub(1, std::memory_order_acq_rel) == 1) delete this;
        }
        bool step() {
            if (cancelled.load(std::memory_order_relaxed)) return finish(State::Cancelled);
            if (!message && !network) {
                const auto status = kind == Kind::Recipient || kind == Kind::Propagation
                    ? rs_handheld_stamp_create(material, uint8_t(kind), cost, seed,
                        uint64_t{8} << ((cost + 255u) / 256u), &message)
                    : rs_handheld_network_stamp_create(kind == Kind::Link, material, cost, seed, &network);
                wipe(seed, sizeof seed);
                if (status != RS_HANDHELD_OK) return finish(State::Failed);
            }
#ifdef ARDUINO
            const uint32_t began = micros();
#endif
            rs_handheld_status_t status;
            if (message) {
                const bool preparing = progress.state == 0;
                status = rs_handheld_stamp_step(message, preparing ? 4 : 0,
                    preparing ? 0 : 256, &progress);
            } else {
                // An X25519 candidate is much more expensive than a hash.
                status = rs_handheld_network_stamp_step(network,
                    kind == Kind::Link ? 2 : 1024, RustEntropy::fill, &progress);
            }
#ifdef ARDUINO
            const uint32_t elapsed = uint32_t(micros() - began);
            if (elapsed > maxSliceUs) maxSliceUs = elapsed;
#endif
            if (status != RS_HANDHELD_OK) return finish(State::Failed);
            if (progress.state == 2) return finish(State::Complete);
            if (progress.state == 3) return finish(State::Exhausted);
            if (progress.state == 4) return finish(State::Cancelled);
            if (progress.state == 1) state.store(State::Searching, std::memory_order_relaxed);
            slices.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        bool finish(State value) {
            state.store(value, std::memory_order_release);
            return true;
        }
    };

    bool submit(const uint8_t* material, size_t length, const uint8_t seed[32], Kind kind,
                uint16_t cost, uint64_t now) {
        if (_job || !material || !seed) return false;
#ifdef ARDUINO
        kick(now);
        if (!_running.load(std::memory_order_acquire)) return false;
#endif
        auto* job = new (std::nothrow) Job;
        if (!job) return false;
        memcpy(job->material, material, length);
        memcpy(job->seed, seed, sizeof job->seed);
        job->kind = kind; job->cost = cost;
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
        reset(); _job = job; _state = State::Preparing;
        _lastActive = now;
        return true;
    }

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
            bool busy = false;
            for (auto& slot : _jobs) {
                auto* job = slot.load(std::memory_order_acquire);
                if (!job) continue;
                busy = true;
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
    State _state = State::Idle;
    uint32_t _maxSliceUs = 0;
    uint64_t _lastActive = 0;
    uint32_t _lastSlice = 0;
};
static_assert(sizeof(RustStampWork) <= handheld::ResourceBudget::StampOwner,
              "Stamp result handle exceeds its retained budget");

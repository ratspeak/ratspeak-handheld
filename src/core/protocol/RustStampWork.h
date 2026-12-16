#pragma once

#include <Arduino.h>
#include <atomic>
#include <new>
#include "protocol/RustEntropy.h"
#include "protocol/StampLimit.h"
#include "ratspeak_protocol.h"
#include "runtime/ResourceBudget.h"
#ifdef ARDUINO
#include <esp_freertos_hooks.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <sha/sha_dma.h>
#endif

// ESP32-S3 SHA engine for stamp searches: 86k inbox attempts/s on a T-Deck Plus against a few
// hundred in software (T6). Every stamp it finds is re-checked in software.
#ifndef RATSPEAK_STAMP_HW_SHA
#define RATSPEAK_STAMP_HW_SHA 1
#endif

// A job owns all its inputs. Only the worker touches its Rust handle, and the
// protocol owner receives the result after publication. Cancellation can drop
// the caller's reference even while a slice is running.
class RustStampWork {
public:
    enum class State : uint8_t { Idle, Searching, Complete, Exhausted, Cancelled, Failed };
    enum class Kind : uint8_t { Recipient, Propagation, Destination, Link };
    // How candidates are hashed: the Lite crates' SHA-256, the SHA engine, or the firmware's own
    // SHA-256 from internal RAM. Every stamp found outside Lite is re-checked by Lite.
    enum class Hash : uint8_t { Lite, Engine, Internal };
    static const char* hashName(Hash hash) { return hash == Hash::Engine ? "hw" : hash == Hash::Internal ? "iram" : "sw"; }
    static Hash defaultHash() { return hardwareSha() ? Hash::Engine : Hash::Lite; }
    static constexpr uint16_t MaxCostFp = RS_HANDHELD_STAMP_COST_MAX_FP;
    RustStampWork() = default;
    ~RustStampWork() { reset(); }
    RustStampWork(const RustStampWork&) = delete;
    RustStampWork& operator=(const RustStampWork&) = delete;

    bool start(const uint8_t material[32], uint8_t kind, uint16_t costFp, uint64_t now) {
        return startMessage(material, kind, costFp, now, defaultHash());
    }
    // The timing bench picks the hash and core explicitly.
    // `otherCore` runs it in software on core 1 below every application task (timing bench).
    bool startMessage(const uint8_t material[32], uint8_t kind, uint16_t costFp, uint64_t now,
                      Hash hash, bool otherCore = false) {
        if (_job || !material || kind > 1 || costFp > MaxCostFp) return false;
        if (costFp == 0) {
            reset(); _state = State::Complete; return true;
        }
        uint8_t seed[32]; RustEntropy::fill(seed, sizeof seed);
        const bool admitted = submit(material, 32, seed, Kind(kind), costFp, now, hash, otherCore);
        wipe(seed, sizeof seed);
        if (admitted) _limitMs = handheld::stamps::messageLimitMs(costFp, _boardRate.load(std::memory_order_relaxed));
        return admitted;
    }
    bool startDestination(const uint8_t material[90], uint16_t costFp, uint64_t now) {
        uint8_t seed[32]; RustEntropy::fill(seed, sizeof seed);
        const bool admitted = submit(material, 90, seed, Kind::Destination, costFp, now, defaultHash());
        wipe(seed, sizeof seed);
        return admitted;
    }
    bool startLink(const uint8_t destination[16], const uint8_t edSeed[32], uint16_t costFp, uint64_t now) {
        return startLink(destination, edSeed, costFp, now, defaultHash());
    }
    bool startLink(const uint8_t destination[16], const uint8_t edSeed[32], uint16_t costFp, uint64_t now,
                   Hash hash) {
        return submit(destination, 16, edSeed, Kind::Link, costFp, now, hash);
    }
    void poll(uint64_t now) {
        if (!_job) return;
#ifdef ARDUINO
        kick(now, _job->worker);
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
                // The record of the stopped search stays readable until the next start or reset.
                const uint32_t tried = attempts();
                const uint16_t cost = _cost;
                const Hash hash = _job->hash;
                const uint32_t slice = _job->maxSliceUs;
                const uint64_t started = _startedMs;
                reset();
                _state = State::Failed; _progress.attempts = tried; _cost = cost; _hash = hash;
                _maxSliceUs = slice; _startedMs = started; _elapsedMs = now - started;
                Serial.printf("[STAMP] stopped at the time limit, cost=%u/256 attempts=%lu elapsed=%lums rate=%lu/s sha=%s\n",
                              unsigned(_cost), (unsigned long)tried, (unsigned long)_elapsedMs,
                              (unsigned long)(uint64_t(tried) * 1000 / _elapsedMs), hashName(_hash));
            }
            return;
        }
        _state = state;
        _progress = _job->progress;
        _maxSliceUs = _job->maxSliceUs;
        _hash = _job->hash;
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
        _cost = 0; _hash = Hash::Lite;
    }
    bool busy() const { return _job != nullptr; }
    State state() const { return _state; }
    const rs_handheld_stamp_progress_t& progress() const { return _progress; }
    uint32_t maxSliceUs() const { return _maxSliceUs; }
    // Owner-side reads; the worker publishes attempts once per slice.
    uint64_t startedMs() const { return _startedMs; }
    uint64_t elapsedMs() const { return _elapsedMs; }
    uint16_t costFp() const { return _cost; }
    Hash usedHash() const { return _hash; }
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
                      (unsigned long)(attempts * 1000 / ms), (unsigned long)_maxSliceUs, hashName(_hash));
    }
    static bool hardwareSha() { return _hardwareSha.load(std::memory_order_relaxed); }
#ifdef ARDUINO
    // SHA-256 of a short message on the engine, from internal RAM (StampEngine.cpp); the caller
    // holds the engine (esp_sha_acquire_hardware) around the search step.
    static void engineHash(const uint8_t* data, size_t length, uint8_t* digest);
    // Engine timing without the search: CPU cycles per 64-byte-message hash as the search does
    // it, and per bare block (fill, start, wait). The caller must not hold the engine.
    static void engineCycles(uint32_t count, uint32_t& perHash, uint32_t& perBlock);
#endif
    // Path-request stamps are searched inline on the protocol owner's task: one call is a few
    // milliseconds either way (one-block hashes on the engine; Lite's software is ~10x slower).
    static constexpr uint32_t PathEngineAttempts = 2048, PathSoftwareAttempts = 256;
    // One step of the queued path-request stamp, on the SHA engine while it is trusted. The
    // engine is taken only while a stamp is waiting.
    static rs_handheld_status_t stepPathStamp(rs_handheld_rns_t* ctx, uint64_t now) {
        uint8_t seed[14]; RustEntropy::fill(seed, sizeof seed);
#ifdef ARDUINO
        if (hardwareSha()) {
            auto status = rs_handheld_rns_step_path_stamp(ctx, now, seed, nullptr, 0);
            if (status != RS_HANDHELD_PENDING) return status;
            esp_sha_acquire_hardware();
            status = rs_handheld_rns_step_path_stamp(ctx, now, seed, engineHash, PathEngineAttempts);
            esp_sha_release_hardware();
            if (status != RS_HANDHELD_ERR_CRYPTO) return status;
            Serial.println("[STAMP] SHA engine result refused; using software");
            setHardwareSha(false);
            return RS_HANDHELD_PENDING;
        }
#endif
        return rs_handheld_rns_step_path_stamp(ctx, now, seed, nullptr, PathSoftwareAttempts);
    }
    // Lowest free stack seen on a stamp worker while stepping each kind of job (bytes).
    static uint32_t stackFree(Kind kind) { return _stackFree[uint8_t(kind)].load(std::memory_order_relaxed); }
    static void setHardwareSha(bool on) { _hardwareSha.store(on, std::memory_order_relaxed); }
    // The board's stamp rate (BOARD_STAMP_RATE), set at boot; it scales the message stamp time
    // limit. Unset, every search gets the 30-minute cap.
    static void setBoardRate(uint32_t rate) { _boardRate.store(rate, std::memory_order_relaxed); }
private:
    static constexpr uint64_t StallMs = 120000;
    static void wipe(uint8_t* bytes, size_t count) {
        volatile uint8_t* p = bytes;
        while (count--) *p++ = 0;
    }
    // SHA-256 of a short message from internal RAM (StampEngine.cpp), in software.
    static void internalHash(const uint8_t* data, size_t length, uint8_t* digest);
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
        uint8_t worker = 0;
        Hash hash = Hash::Lite;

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
#ifdef ARDUINO
            const rs_handheld_sha256_fn hash = this->hash == Hash::Engine ? engineHash :
                this->hash == Hash::Internal ? internalHash : nullptr;
#else
            const rs_handheld_sha256_fn hash = nullptr;
#endif
            slice = minSlice();
            if (kind == Kind::Recipient || kind == Kind::Propagation)
                return rs_handheld_stamp_create(material, cost, seed, hash, &message) == RS_HANDHELD_OK;
            return rs_handheld_network_stamp_create(kind == Kind::Link, material, cost, seed, hash, &network) ==
                RS_HANDHELD_OK;
        }
        // Link keys come in batches sharing one field inversion; hashes in any number.
        uint32_t minSlice() const { return kind == Kind::Link ? RS_HANDHELD_LINK_BATCH : 1; }
        uint32_t maxSlice() const { return kind == Kind::Link ? 4 * RS_HANDHELD_LINK_BATCH : RS_HANDHELD_STAMP_STEP_MAX; }
        bool step() {
            if (cancelled.load(std::memory_order_relaxed)) return finish(State::Cancelled);
            if (!message && !network) {
                const bool created = create();
                // A Link seed stays for a software restart; the caller keeps it for the request anyway.
                if (kind != Kind::Link) wipe(seed, sizeof seed);
                if (!created) return finish(State::Failed);
            }
#ifdef ARDUINO
            const uint32_t began = micros();
            const bool engine = hash == Hash::Engine;
            if (engine) esp_sha_acquire_hardware();
#endif
            const auto status = message
                ? rs_handheld_stamp_step(message, slice, &progress)
                : rs_handheld_network_stamp_step(network, slice, RustEntropy::fill, &progress);
#ifdef ARDUINO
            if (engine) esp_sha_release_hardware();
            const uint32_t elapsed = uint32_t(micros() - began);
            if (elapsed > maxSliceUs) maxSliceUs = elapsed;
            // Slices of roughly 4-16 ms: long enough to amortize the yield, short enough to stop.
            if (elapsed < 4000 && slice < maxSlice()) slice *= 2;
            else if (elapsed > 16000 && slice > minSlice()) slice /= 2;
#endif
            if (status == RS_HANDHELD_ERR_INTERNAL && hash != Hash::Lite) {
                // The hash disagreed with Lite's: stamp with Lite's from here on.
                Serial.println("[STAMP] SHA engine result refused; using software");
                if (hash == Hash::Engine) _hardwareSha.store(false, std::memory_order_relaxed);
                rs_handheld_stamp_destroy(message); message = nullptr;
                rs_handheld_network_stamp_destroy(network); network = nullptr;
                hash = Hash::Lite;
                if (kind != Kind::Link) RustEntropy::fill(seed, sizeof seed);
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
                uint16_t cost, uint64_t now, Hash hash, bool otherCore = false) {
        if (_job || !material || !seed) return false;
        const uint8_t worker = otherCore ? 1 : 0;
#ifdef ARDUINO
        kick(now, worker);
        if (!_running[worker].load(std::memory_order_acquire)) return false;
#endif
        auto* job = new (std::nothrow) Job;
        if (!job) return false;
        memcpy(job->material, material, length);
        memcpy(job->seed, seed, sizeof job->seed);
        job->kind = kind; job->cost = cost; job->hash = hash; job->worker = worker;
#ifdef ARDUINO
        job->refs.store(2, std::memory_order_relaxed);
        bool queued = false;
        for (auto& slot : _jobs[worker]) {
            Job* empty = nullptr;
            if (slot.compare_exchange_strong(empty, job, std::memory_order_release)) {
                queued = true; break;
            }
        }
        if (!queued) { delete job; return false; }
        kick(now, worker);
#endif
        reset(); _job = job; _state = State::Searching;
        _lastActive = _startedMs = now; _cost = cost;
        return true;
    }

    inline static std::atomic<bool> _hardwareSha{RATSPEAK_STAMP_HW_SHA != 0};
    inline static std::atomic<uint32_t> _boardRate{0};
    inline static std::atomic<uint32_t> _stackFree[4]{UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX};
#ifdef ARDUINO
    // All protocol clients share one task and queue on core 0 (worker 0). The worker does no I/O
    // other than entropy and yields to the radio/service and idle tasks after every slice.
    // Worker 1 runs on core 1 at idle priority, so it only uses time no application task wants.
    inline static std::atomic<Job*> _jobs[2][6]{};
    inline static std::atomic<bool> _running[2]{};
    inline static uint64_t _retryAt[2] = {}; // protocol owner only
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
    static void kick(uint64_t now, uint8_t worker) {
        if (_running[worker].load(std::memory_order_acquire) || now < _retryAt[worker]) return;
        constexpr uint32_t caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
        constexpr size_t stack = handheld::ResourceBudget::StampWorkerStack;
        using Budget = handheld::ResourceBudget;
#ifdef RSCARDPUTER
        constexpr size_t floor = Budget::CardInternalFree;
#else
        constexpr size_t floor = Budget::LargeInternalFree;
#endif
        _retryAt[worker] = now + 1000;
        if (heap_caps_get_free_size(caps) < floor + stack + 1024 ||
            heap_caps_get_largest_free_block(caps) < stack + 1024) return;
        bool idle = false;
        if (!_running[worker].compare_exchange_strong(idle, true)) return;
        if (!_idleHooked) {
            _idleSeen.store(xTaskGetTickCount(), std::memory_order_relaxed);
            _idleHooked = esp_register_freertos_idle_hook_for_cpu(noteIdle, 0) == ESP_OK;
        }
        if (xTaskCreatePinnedToCore(run, worker ? "ratspeak-stamp1" : "ratspeak-stamp", stack,
                reinterpret_cast<void*>(uintptr_t(worker)), worker ? tskIDLE_PRIORITY : 1, nullptr, worker) != pdPASS)
            _running[worker].store(false, std::memory_order_release);
    }
    static void run(void* argument) {
        const auto worker = uint8_t(reinterpret_cast<uintptr_t>(argument));
        auto& jobs = _jobs[worker];
        uint32_t idleSince = millis();
        while (true) {
            // Message and Link stamps hold up something a person is waiting for; background
            // destination mining waits while any of them is queued.
            bool busy = false, foreground = false;
            for (auto& slot : jobs) {
                const auto* job = slot.load(std::memory_order_acquire);
                foreground |= job && job->foreground();
            }
            for (auto& slot : jobs) {
                auto* job = slot.load(std::memory_order_acquire);
                if (!job) continue;
                busy = true;
                if (foreground && !job->foreground() && !job->cancelled.load(std::memory_order_relaxed)) {
                    job->slices.fetch_add(1, std::memory_order_relaxed); // waiting, not stalled
                    continue;
                }
                const auto kind = uint8_t(job->kind);
                const bool done = job->step();
                const uint32_t free = uxTaskGetStackHighWaterMark(nullptr);
                if (free < _stackFree[kind].load(std::memory_order_relaxed))
                    _stackFree[kind].store(free, std::memory_order_relaxed);
                if (done) {
                    slot.store(nullptr, std::memory_order_release);
                    job->release();
                }
                if (worker) taskYIELD();
                else yieldToIdle();
            }
            if (busy) idleSince = millis();
            else if (uint32_t(millis() - idleSince) >= 15000) break;
            else vTaskDelay(1);
        }
        _running[worker].store(false, std::memory_order_release);
        vTaskDelete(nullptr);
    }
#endif
    Job* _job = nullptr;
    rs_handheld_stamp_progress_t _progress{};
    uint64_t _lastActive = 0, _startedMs = 0, _elapsedMs = 0, _limitMs = 0;
    uint32_t _lastSlice = 0, _maxSliceUs = 0;
    uint16_t _cost = 0;
    State _state = State::Idle;
    Hash _hash = Hash::Lite;
};
static_assert(sizeof(RustStampWork) <= handheld::ResourceBudget::StampOwner,
              "Stamp result handle exceeds its retained budget");

#pragma once

#include "runtime/TaskOwner.h"
#include "storage/CaptureQuiet.h"
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <atomic>
#include <utility>

namespace handheld::storage {

// Only MessageStore's storage executor registers this task. No protocol, UI or
// configuration ownership changes when the storage adapters use this assertion.
inline std::atomic<TaskHandle_t> workerTask{nullptr};
inline bool isWorker() {
    const auto worker = workerTask.load(std::memory_order_acquire);
    return worker && worker == xTaskGetCurrentTaskHandle();
}
inline void assertOwner() { if (!isWorker()) handheld::assertDeviceOwner(); }
inline bool bindWorker() {
    const auto current = xTaskGetCurrentTaskHandle();
    TaskHandle_t expected = nullptr;
    const bool bound = workerTask.compare_exchange_strong(expected, current) || expected == current;
    configASSERT(bound);
    return bound;
}
inline void clearWorker() { workerTask.store(nullptr, std::memory_order_release); }

// Filesystem transaction ordering is separate from the SPI bus. The registered
// worker may wait for an explicit owner history lease; owner calls only try and
// defer. File/SPI primitives keep their much shorter bus critical sections.
class StorageLease {
public:
    explicit StorageLease(bool acquire = true) { if (acquire) tryAcquire(); }
    ~StorageLease() { release(); }
    StorageLease(const StorageLease&) = delete;
    StorageLease& operator=(const StorageLease&) = delete;
    StorageLease(StorageLease&& other) noexcept : _held(other._held) { other._held = false; }
    StorageLease& operator=(StorageLease&& other) noexcept {
        if (this != &other) { release(); _held = other._held; other._held = false; }
        return *this;
    }
    // Initialize on the setup owner, before constructing any storage worker.
    static bool initialize() {
        handheld::assertDeviceOwner();
        if (!_mutex) _mutex = xSemaphoreCreateRecursiveMutex();
        return _mutex != nullptr;
    }
    bool tryAcquire() {
        assertOwner();
        if (_held) return true;
        const bool worker=isWorker();
        do {
            if (!_mutex) return false;
            if (xSemaphoreTakeRecursive(_mutex, worker ? portMAX_DELAY : 0) != pdTRUE && (worker || !awaitScan())) return false;
            if (_depth || CaptureQuiet::enter()) {
                ++_depth;_held=true;return true;
            }
            xSemaphoreGiveRecursive(_mutex);
            // Accepted executor jobs retain their queue credits while capture
            // runs. Owner calls defer normally; nested in-flight work can finish.
            if (worker) vTaskDelay(1);
        } while (worker);
        return false;
    }
    bool held() const { return _held; }
    void release() {
        if (_held) {
            if (!--_depth) {
                CaptureQuiet::leave();
                if (isWorker()) _scanning.store(false, std::memory_order_release);
            }
            xSemaphoreGiveRecursive(_mutex); _held = false;
        }
    }
    // Worker scans call this between records. An owner that found flash busy takes it here,
    // so its write waits for one record step instead of the whole scan.
    static void yieldToOwner() {
        if (!isWorker() || _depth != 1) return;
        _scanning.store(true, std::memory_order_release);
        if (!_wanted.load(std::memory_order_acquire)) return;
        _depth = 0; CaptureQuiet::leave(); xSemaphoreGiveRecursive(_mutex);
        for (unsigned tick = 0; tick < OwnerWaitTicks && _wanted.load(std::memory_order_acquire); ++tick) vTaskDelay(1);
        for (;;) {
            xSemaphoreTakeRecursive(_mutex, portMAX_DELAY);
            if (CaptureQuiet::enter()) break;
            xSemaphoreGiveRecursive(_mutex); vTaskDelay(1);
        }
        _depth = 1;
    }
private:
    static constexpr unsigned OwnerWaitTicks = 100; // 1 ms ticks
    // Owners never block on a long job, only on a scan that hands over at its next record.
    static bool awaitScan() {
        if (!_scanning.load(std::memory_order_acquire)) return false;
        _wanted.store(true, std::memory_order_release);
        bool taken = false;
        for (unsigned tick = 0; tick < OwnerWaitTicks && !taken; ++tick) {
            vTaskDelay(1); taken = xSemaphoreTakeRecursive(_mutex, 0) == pdTRUE;
        }
        _wanted.store(false, std::memory_order_release);
        return taken;
    }
    inline static SemaphoreHandle_t _mutex = nullptr;
    inline static unsigned _depth = 0; // Protected by the recursive mutex.
    inline static std::atomic<bool> _scanning{false}, _wanted{false};
    bool _held = false;
};

} // namespace handheld::storage

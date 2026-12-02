#pragma once

#include <cstdlib>
#include <new>
#include <vector>
#if defined(BOARD_HAS_PSRAM)
#include <esp_heap_caps.h>
#endif

namespace handheld {

// Blocks under CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL land in internal RAM via
// malloc; long-lived tables and churny JSON request PSRAM explicitly instead.
// Boards without PSRAM keep the ordinary heap.
inline void* psramMalloc(size_t bytes) {
#if defined(BOARD_HAS_PSRAM)
    return heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#else
    return std::malloc(bytes);
#endif
}

inline void* psramRealloc(void* pointer, size_t bytes) {
#if defined(BOARD_HAS_PSRAM)
    return heap_caps_realloc(pointer, bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#else
    return std::realloc(pointer, bytes);
#endif
}

template<class T> struct PsramAllocator {
    using value_type = T;
    PsramAllocator() noexcept = default;
    template<class U> PsramAllocator(const PsramAllocator<U>&) noexcept {}
    T* allocate(size_t count) {
        if (count > size_t(-1) / sizeof(T)) throw std::bad_alloc();
        void* memory = psramMalloc(count * sizeof(T));
        if (!memory) throw std::bad_alloc();
        return static_cast<T*>(memory);
    }
    void deallocate(T* pointer, size_t) noexcept { std::free(pointer); }
    template<class U> bool operator==(const PsramAllocator<U>&) const noexcept { return true; }
    template<class U> bool operator!=(const PsramAllocator<U>&) const noexcept { return false; }
};

#if defined(BOARD_HAS_PSRAM)
template<class T> using PsramVector = std::vector<T, PsramAllocator<T>>;
#else
template<class T> using PsramVector = std::vector<T>;
#endif

} // namespace handheld

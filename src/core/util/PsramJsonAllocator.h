#pragma once

#include "PsramAllocator.h"
#include <ArduinoJson.h>

namespace handheld {

class PsramJsonAllocator final : public ArduinoJson::Allocator {
public:
    static PsramJsonAllocator* instance() { static PsramJsonAllocator allocator; return &allocator; }
    void* allocate(size_t size) override { return psramMalloc(size); }
    void deallocate(void* pointer) override { std::free(pointer); }
    void* reallocate(void* pointer, size_t size) override { return psramRealloc(pointer, size); }
};

} // namespace handheld

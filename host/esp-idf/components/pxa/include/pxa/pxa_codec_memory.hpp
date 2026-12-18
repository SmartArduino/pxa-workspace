#pragma once
#include "pxa/resource_budget.h"

/* Scope is local to the calling task, never a global "current app" lookup.
 * No allocation fallback outside a scope. Allocator descriptors must outlive
 * every returned block. Free uses the block's owner even on another task;
 * realloc with a different scope fails without touching the old block. */
class PxaCodecMemoryScope {
public:
    explicit PxaCodecMemoryScope(const pxa_memory_allocator_t *allocator);
    ~PxaCodecMemoryScope();
    void Set(const pxa_memory_allocator_t *allocator);
    PxaCodecMemoryScope(const PxaCodecMemoryScope&) = delete;
    PxaCodecMemoryScope& operator=(const PxaCodecMemoryScope&) = delete;
private:
    const pxa_memory_allocator_t *previous_;
};

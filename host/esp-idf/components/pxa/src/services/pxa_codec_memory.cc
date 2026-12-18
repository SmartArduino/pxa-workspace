#include "pxa_codec_memory.h"
#include <cstddef>
#include <cstring>
#include <cstdint>
#include <mutex>
#ifdef ESP_PLATFORM
#include "esp_log.h"
#endif

namespace {
// Constant-initialized TLS needs no destructor or FreeRTOS pointer slot.
thread_local const pxa_memory_allocator_t *codec_allocator = nullptr;

struct alignas(std::max_align_t) CodecBlock {
    CodecBlock *next;
};
std::mutex live_mutex;
CodecBlock *live_blocks[64]{};

CodecBlock *&bucket(void *payload) {
    return live_blocks[(reinterpret_cast<uintptr_t>(payload) >> 4) % 64];
}

void *publish(CodecBlock *block) {
    if (!block) return nullptr;
    void *payload = block + 1;
    std::lock_guard<std::mutex> guard(live_mutex);
    auto &head = bucket(payload);
    block->next = head;
    head = block;
    return payload;
}

CodecBlock *detach(void *payload) {
    std::lock_guard<std::mutex> guard(live_mutex);
    auto **link = &bucket(payload);
    while (*link && *link + 1 != payload) link = &(*link)->next;
    auto *block = *link;
    if (block) *link = block->next;
    return block;
}
}
PxaCodecMemoryScope::PxaCodecMemoryScope(const pxa_memory_allocator_t *allocator)
    : previous_(codec_allocator) { codec_allocator = allocator; }
PxaCodecMemoryScope::~PxaCodecMemoryScope() { codec_allocator = previous_; }
void PxaCodecMemoryScope::Set(const pxa_memory_allocator_t *allocator) {
    codec_allocator = allocator;
}
extern "C" void *media_lib_module_malloc(const char *, size_t size) {
    if (!size || size > SIZE_MAX - sizeof(CodecBlock)) return nullptr;
    return publish(static_cast<CodecBlock *>(pxa_memory_allocate(codec_allocator, sizeof(CodecBlock) + size)));
}
extern "C" void *media_lib_module_calloc(const char *, size_t count, size_t size) {
    if (!count || size > SIZE_MAX / count) return nullptr;
    void *memory = media_lib_module_malloc(nullptr, count * size);
    if (memory) std::memset(memory, 0, count * size);
    return memory;
}
extern "C" void *media_lib_module_realloc(const char *, void *memory, size_t size) {
    if (!memory) return media_lib_module_malloc(nullptr, size);
    if (!size) { media_lib_free(memory); return nullptr; }
    if (size > SIZE_MAX - sizeof(CodecBlock)) return nullptr;
    auto *block = detach(memory);
    if (!block) return nullptr;
    auto *resized = static_cast<CodecBlock *>(pxa_memory_resize(codec_allocator, block, sizeof(CodecBlock) + size));
    if (!resized) { publish(block); return nullptr; }
    return publish(resized);
}
extern "C" void media_lib_free(void *memory) {
    if (!memory) return;
    auto *block = detach(memory);
    if (block) pxa_memory_release(block);
#ifdef ESP_PLATFORM
    else ESP_LOGW("PxaCodec", "Ignored unowned codec buffer during cleanup");
#endif
}

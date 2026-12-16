#pragma once
#include <cstddef>
enum { MALLOC_CAP_SPIRAM = 1, MALLOC_CAP_8BIT = 2 };
void* heap_caps_aligned_alloc(size_t, size_t, int);
enum { MALLOC_CAP_INTERNAL = 4, MALLOC_CAP_DMA = 8 };
void heap_caps_free(void*);

#ifndef PXA_CODEC_MEMORY_H
#define PXA_CODEC_MEMORY_H
#include "pxa/pxa_codec_memory.hpp"

/* The selected esp_audio_codec objects use these media_lib_sal hooks.
 * ABI: espressif/esp-adf-libs/media_lib_sal/include/media_lib_os.h.
 * Keep a post-link audit: new allocation imports must not bypass this adapter. */
extern "C" {
void *media_lib_module_malloc(const char *module, size_t size);
void *media_lib_module_calloc(const char *module, size_t count, size_t size);
void *media_lib_module_realloc(const char *module, void *memory, size_t size);
void media_lib_free(void *memory);
}
#endif

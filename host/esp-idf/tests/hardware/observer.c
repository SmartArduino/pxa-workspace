// SPDX-License-Identifier: Apache-2.0
#include <stdatomic.h>
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "pxa/pxa_host.h"
#include "pxa/pxa_esp_surface.h"
#include "pxsys/reference_lvgl.h"

/* Link-time observation for an isolated PCM-only workload. Exclude initial
 * silence and the intentional drain at shutdown by comparing two live readings. */
static atomic_uint pcm_blocks, short_blocks, audio_stack;
static atomic_uint catalog_ms;
size_t __real_pxa_esp_audio_render(int16_t *output, size_t capacity);
size_t __wrap_pxa_esp_audio_render(int16_t *output, size_t capacity) {
    size_t n = __real_pxa_esp_audio_render(output, capacity);
    if (n || atomic_load_explicit(&pcm_blocks, memory_order_relaxed)) {
        unsigned count = atomic_fetch_add_explicit(&pcm_blocks, 1, memory_order_relaxed);
        if (n < capacity) atomic_fetch_add_explicit(&short_blocks, 1, memory_order_relaxed);
        if ((count & 255u) == 0)
            atomic_store(&audio_stack, uxTaskGetStackHighWaterMark(NULL));
    }
    return n;
}

void __real_pxsys_reference_lvgl_refresh_apps(pxsys_reference_lvgl_t *ui);
void __wrap_pxsys_reference_lvgl_refresh_apps(pxsys_reference_lvgl_t *ui) {
    if (!atomic_load(&catalog_ms) && pxa_host_package_catalog_status() == PXA_STATUS_OK)
        atomic_store(&catalog_ms, esp_log_timestamp());
    __real_pxsys_reference_lvgl_refresh_apps(ui);
}

bool __real_pxa_esp_surface_perf_stop(pxa_esp_surface_perf_info_t *info);
bool __wrap_pxa_esp_surface_perf_stop(pxa_esp_surface_perf_info_t *info) {
    bool ok = __real_pxa_esp_surface_perf_stop(info);
    if (ok) {
        const uint32_t caps = MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL;
        ESP_LOGI("HostProbe", "catalog_ms=%u blocks=%u short=%u audio_stack=%u dma_min=%u dma_largest=%u",
                 atomic_load(&catalog_ms), atomic_load(&pcm_blocks), atomic_load(&short_blocks),
                 atomic_load(&audio_stack), (unsigned)heap_caps_get_minimum_free_size(caps),
                 (unsigned)heap_caps_get_largest_free_block(caps));
    }
    return ok;
}

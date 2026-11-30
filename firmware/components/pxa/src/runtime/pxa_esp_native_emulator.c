// SPDX-License-Identifier: Apache-2.0
#include "pxa_esp_native_emulator.h"
#include "pxa_native_emulator.h"
#include "native_approved.h"

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_cache.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_mmu_map.h"
#include "esp_timer.h"
#include "pxa/esp/pxa_esp_mbedtls.h"
#include "pxa/wire.h"
#include "sdkconfig.h"

#define EMULATOR_TAG "PxaNativeEmulator"
#define EMULATOR_RESOURCE ((pxa_resource_type_t)33028u)
#define EMULATOR_MAX_STATE_BYTES (64u * 1024u)

typedef struct {
    pxa_emulator_entry_t entry;
    void *module_bytes;
    void *exec;
    unsigned backend;
    max_align_t state[];
} emulator_t;

/* The existing runtime task serializes open, I/O and destruction. */
static emulator_t *active;

static void emulator_close(void *context) {
    emulator_t *emulator = context;
    if (emulator->exec && esp_mmu_unmap(emulator->exec) != ESP_OK) {
        /* Keep the physical page owned if an executable alias still exists. */
        ESP_LOGE(EMULATOR_TAG, "Unable to remove executable mapping");
    } else {
        free(emulator->module_bytes);
    }
    if (active == emulator) active = NULL;
    const unsigned backend = emulator->backend;
    free(emulator);
    ESP_LOGI(EMULATOR_TAG, "close backend=%u psram_free=%u", backend,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
}

static int32_t emulator_io(void *context, uint32_t operation, uint8_t *data,
                           size_t size) {
    if (operation != PXA_NATIVE_EMULATOR_FRAME) return PXA_STATUS_UNSUPPORTED;
    if (!data || size != sizeof(pxa_emulator_frame_t) ||
        (uintptr_t)data % _Alignof(pxa_emulator_frame_t) != 0)
        return PXA_STATUS_INVALID_ARGUMENT;
    emulator_t *emulator = context;
    return emulator->entry(PXA_EMULATOR_STEP, emulator->state,
                           (pxa_emulator_frame_t *)data) == 0
        ? PXA_STATUS_OK : PXA_STATUS_IO_ERROR;
}

static pxa_status_t module_load(const char *root, void **storage, void **exec) {
    static const uint8_t approved[] = PXA_EMULATOR_IMAGE_SHA256;
    _Static_assert(PXA_EMULATOR_IMAGE_BYTES <= CONFIG_MMU_PAGE_SIZE,
                   "The approved module must fit in one page");
    char path[256];
    int length = snprintf(path, sizeof(path), "%s/assets/" PXA_NATIVE_EMULATOR_FILE, root);
    if (length < 0 || (size_t)length >= sizeof(path)) return PXA_STATUS_INVALID_ARGUMENT;
    FILE *file = fopen(path, "rb");
    if (!file) return PXA_STATUS_NOT_FOUND;
    uint8_t *image = heap_caps_aligned_alloc(CONFIG_MMU_PAGE_SIZE, CONFIG_MMU_PAGE_SIZE,
                                             MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!image) {
        fclose(file);
        return PXA_STATUS_RESOURCE_LIMIT;
    }
    const size_t read_bytes = fread(image, 1, PXA_EMULATOR_IMAGE_BYTES, file);
    const int tail = fgetc(file);
    const int io_error = ferror(file);
    fclose(file);
    pxa_status_t status = PXA_STATUS_DENIED;
    uint8_t digest[sizeof(approved)];
    if (io_error) {
        status = PXA_STATUS_IO_ERROR;
    } else if (read_bytes == PXA_EMULATOR_IMAGE_BYTES && tail == EOF &&
               pxa_esp_mbedtls_sha256(image, read_bytes, digest) == PXA_STATUS_OK &&
               memcmp(digest, approved, sizeof(approved)) == 0) {
        const size_t line = esp_cache_get_line_size_by_addr(image);
        if (line && esp_cache_msync(image, (read_bytes + line - 1) & ~(line - 1),
                                     ESP_CACHE_MSYNC_FLAG_DIR_C2M |
                                     ESP_CACHE_MSYNC_FLAG_TYPE_DATA) == ESP_OK) {
            esp_paddr_t physical;
            mmu_target_t target;
            void *mapped = NULL;
            if (esp_mmu_vaddr_to_paddr(image, &physical, &target) == ESP_OK &&
                target == MMU_TARGET_PSRAM0 &&
                esp_mmu_map(physical, CONFIG_MMU_PAGE_SIZE, target,
                            MMU_MEM_CAP_EXEC | MMU_MEM_CAP_READ | MMU_MEM_CAP_32BIT,
                            ESP_MMU_MMAP_FLAG_PADDR_SHARED, &mapped) == ESP_OK) {
                __asm__ volatile("fence.i" ::: "memory");
                *storage = image;
                *exec = mapped;
                return PXA_STATUS_OK;
            }
        }
        status = PXA_STATUS_UNAVAILABLE;
    }
    free(image);
    return status;
}

static pxa_status_t create_emulator(const char *root, unsigned backend,
                                    emulator_t **output) {
    const int64_t started = esp_timer_get_time();
    void *bytes = NULL;
    void *exec = NULL;
    pxa_emulator_entry_t entry = pxa_emulator_entry;
    if (backend == PXA_EMULATOR_DYNAMIC) {
        pxa_status_t status = module_load(root, &bytes, &exec);
        if (status != PXA_STATUS_OK) return status;
        _Static_assert(sizeof(entry) == sizeof(exec), "Unsupported pointer ABI");
        memcpy(&entry, &exec, sizeof(entry));
    }
    const int32_t state_bytes = entry(PXA_EMULATOR_STATE_BYTES, NULL, NULL);
    pxa_status_t status = PXA_STATUS_PROTOCOL_ERROR;
    if (state_bytes > 0 && (uint32_t)state_bytes <= EMULATOR_MAX_STATE_BYTES) {
        emulator_t *emulator = heap_caps_calloc(1, sizeof(*emulator) + (size_t)state_bytes,
                                                MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (emulator) {
            *emulator = (emulator_t){.entry = entry, .module_bytes = bytes,
                                     .exec = exec, .backend = backend};
            if (entry(PXA_EMULATOR_RESET, emulator->state, NULL) == 0) {
                *output = emulator;
                ESP_LOGI(EMULATOR_TAG, "open backend=%u state_bytes=%ld image_bytes=%u"
                         " mapped_bytes=%u open_us=%lld psram_free=%u",
                         backend, (long)state_bytes, exec ? PXA_EMULATOR_IMAGE_BYTES : 0u,
                         exec ? CONFIG_MMU_PAGE_SIZE : 0u,
                         (long long)(esp_timer_get_time() - started),
                         (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
                return PXA_STATUS_OK;
            }
            emulator_close(emulator);
            return status;
        }
        status = PXA_STATUS_RESOURCE_LIMIT;
    }
    if (!exec || esp_mmu_unmap(exec) == ESP_OK) free(bytes);
    return status;
}

pxa_status_t pxa_esp_native_emulator_open(
    pxa_runtime_t *runtime, pxa_component_t component,
    const pxa_message_view_t *message, const char *identity, const char *root) {
    static const char allowed[] = CONFIG_PXA_NATIVE_EMULATOR_PUBLISHER ":" PXA_NATIVE_EMULATOR_APP;
    if (sizeof(CONFIG_PXA_NATIVE_EMULATOR_PUBLISHER) != 65u ||
        strcmp(identity, allowed) != 0 || !*root)
        return PXA_STATUS_DENIED;
    if (message->opcode != PXA_NATIVE_EMULATOR_OPEN || !message->request_token)
        return PXA_STATUS_UNSUPPORTED;
    if (message->payload.size != 2 || message->payload.data[0] != PXA_NATIVE_EMULATOR_ABI ||
        (message->payload.data[1] != PXA_EMULATOR_STATIC &&
         message->payload.data[1] != PXA_EMULATOR_DYNAMIC))
        return PXA_STATUS_INVALID_ARGUMENT;
    if (active) return PXA_STATUS_BUSY;
    static const pxa_resource_ops_t operations = {
        .struct_size = sizeof(operations),
        .io = emulator_io,
    };
    pxa_status_t status = pxa_request_begin_reserved(runtime, component, message->request_token,
        PXA_NATIVE_EMULATOR_SERVICE, message->opcode, 0, sizeof(uint32_t) + sizeof(uint64_t));
    if (status != PXA_STATUS_OK) return status;
    status = pxa_request_commit(runtime, component, message->request_token);
    emulator_t *emulator = NULL;
    pxa_handle64_t handle = 0;
    if (status == PXA_STATUS_OK)
        status = create_emulator(root, message->payload.data[1], &emulator);
    if (status == PXA_STATUS_OK) {
        active = emulator;
        const pxa_resource_t resource = {emulator, &operations, emulator_close};
        status = pxa_handle_open64(runtime, component, EMULATOR_RESOURCE, 0, &resource, &handle);
        if (status != PXA_STATUS_OK) emulator_close(emulator);
    }
    uint8_t reply[sizeof(uint64_t)];
    pxa_write_u64(reply, handle);
    if (pxa_request_complete(runtime, component, message->request_token, status,
                             status == PXA_STATUS_OK ? reply : NULL,
                             status == PXA_STATUS_OK ? sizeof(reply) : 0) != PXA_STATUS_OK) {
        if (handle) (void)pxa_handle_close64(runtime, component, handle);
        (void)pxa_request_cancel(runtime, component, message->request_token);
    }
    return PXA_STATUS_OK;
}

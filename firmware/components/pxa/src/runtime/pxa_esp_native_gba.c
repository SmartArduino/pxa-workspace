// SPDX-License-Identifier: Apache-2.0
#include "pxa_esp_native_gba.h"
#include "pxa_native_gba.h"
#include "pxa/fs.h"
#include "pxa/wire.h"

#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_rom_crc.h"
#include "sdkconfig.h"

#ifdef CONFIG_PXA_NATIVE_GBA_DYNAMIC
#include <stdio.h>
#include "esp_cache.h"
#include "esp_chip_info.h"
#include "esp_mmu_map.h"
#include "gba_approved.h"
#include "pxa/esp/pxa_esp_mbedtls.h"
#endif

#define GBA_CACHE_SLOTS 32u
#define GBA_PACKET_STRIDE (PXA_NATIVE_GBA_PAGE_SIZE + 64u)
#define GBA_STATE_LIMIT (1024u * 1024u)
#define GBA_RESOURCE ((pxa_resource_type_t)33029u)

typedef struct {
    pxa_runtime_t *runtime;
    pxa_component_t component;
    pxa_handle64_t rom;
    uint64_t cookie;
    uint32_t rom_bytes, crc, pages, slot_count;
    uint32_t tags[GBA_CACHE_SLOTS];
    uint8_t title[12];
    uint8_t *cache;
    uint8_t *battery;
    int32_t (*step)(void *, pxa_native_gba_frame_t *);
    void *state;
#ifdef CONFIG_PXA_NATIVE_GBA_DYNAMIC
    uint8_t *image;
    void *executable;
#endif
    bool scanning;
} gba_context_t;

static gba_context_t *active;

static void close_gba(void *context) {
    gba_context_t *gba = context;
#ifdef CONFIG_PXA_NATIVE_GBA_DYNAMIC
    /* Keep the physical allocation owned if an executable alias still exists. */
    if (!gba->executable || esp_mmu_unmap(gba->executable) == ESP_OK) free(gba->image);
    else ESP_LOGE("PxaNativeGba", "Failed to remove executable mapping");
#endif
    free(gba->state);
    free(gba->cache);
    if (active == gba) active = NULL;
    free(gba);
}

static const uint8_t *read_page(void *context, uint32_t offset) {
    gba_context_t *gba = context;
    const unsigned index = offset / PXA_NATIVE_GBA_PAGE_SIZE;
    if (index >= gba->pages || (offset & (PXA_NATIVE_GBA_PAGE_SIZE - 1u))) return NULL;
    const unsigned slot = index & (GBA_CACHE_SLOTS - 1u);
    uint8_t *data = gba->cache + slot * GBA_PACKET_STRIDE + 64u;
    if (gba->tags[slot] == index + 1u) return data;
    uint8_t *packet = data - PXA_FS_READ_AT_HEADER_BYTES;
    uint32_t bytes = gba->rom_bytes - offset;
    if (bytes > PXA_NATIVE_GBA_PAGE_SIZE) bytes = PXA_NATIVE_GBA_PAGE_SIZE;
    pxa_write_u64(packet, offset);
    pxa_write_u64(packet + 8, ++gba->cookie);
    pxa_write_u32(packet + 16, bytes);
    pxa_write_u32(packet + 20, 0);
    gba->tags[slot] = 0;
    if (pxa_runtime_io64(gba->runtime, gba->component, gba->rom, PXA_FS_IO_READ_AT,
        packet, PXA_FS_READ_AT_HEADER_BYTES + bytes) != (int32_t)bytes) return NULL;
    /* The core loads aligned 32-bit words, including a short final ROM word. */
    if (bytes & 3u) memset(data + bytes, 0, 4u - (bytes & 3u));
    gba->tags[slot] = index + 1u;
    if (gba->scanning) {
        gba->crc = esp_rom_crc32_le(gba->crc, data, bytes);
        if (!offset) memcpy(gba->title, data + 0xa0, sizeof(gba->title));
    }
    return data;
}

static int32_t gba_io(void *context, uint32_t operation, uint8_t *data, size_t size) {
    gba_context_t *gba = context;
    if (operation == PXA_NATIVE_GBA_STEP) {
        if (!data || size != sizeof(pxa_native_gba_frame_t) ||
            (uintptr_t)data % _Alignof(pxa_native_gba_frame_t)) return PXA_STATUS_INVALID_ARGUMENT;
        pxa_native_gba_frame_t *frame = (pxa_native_gba_frame_t *)data;
        if (frame->outputs & ~(PXA_NATIVE_GBA_VIDEO | PXA_NATIVE_GBA_AUDIO)) return PXA_STATUS_INVALID_ARGUMENT;
        return gba->step(gba->state, frame) == 0 ? PXA_STATUS_OK : PXA_STATUS_IO_ERROR;
    }
    if (operation != PXA_NATIVE_GBA_BATTERY_READ && operation != PXA_NATIVE_GBA_BATTERY_WRITE)
        return PXA_STATUS_UNSUPPORTED;
    if (!data || size != PXA_NATIVE_GBA_BATTERY_SIZE) return PXA_STATUS_INVALID_ARGUMENT;
    if (operation == PXA_NATIVE_GBA_BATTERY_READ) memcpy(data, gba->battery, size);
    else memcpy(gba->battery, data, size);
    return PXA_STATUS_OK;
}

#ifdef CONFIG_PXA_NATIVE_GBA_DYNAMIC
static pxa_status_t load_gba_module(gba_context_t *gba, const char *root,
                                    pxa_gba_query_fn *query) {
    esp_chip_info_t chip;
    esp_chip_info(&chip);
    if (chip.revision < 302) return PXA_STATUS_UNSUPPORTED;
    static const uint8_t approved[] = PXA_GBA_IMAGE_SHA256;
    static const size_t mapped_size = (PXA_GBA_IMAGE_BYTES + CONFIG_MMU_PAGE_SIZE - 1u) &
                                     ~(size_t)(CONFIG_MMU_PAGE_SIZE - 1u);
    char path[256];
    int count = snprintf(path, sizeof(path), "%s/assets/" PXA_NATIVE_GBA_IMAGE, root);
    if (count < 0 || (size_t)count >= sizeof(path)) return PXA_STATUS_INVALID_ARGUMENT;
    FILE *file = fopen(path, "rb");
    if (!file) return PXA_STATUS_NOT_FOUND;
    gba->image = heap_caps_aligned_alloc(CONFIG_MMU_PAGE_SIZE, mapped_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!gba->image) { fclose(file); return PXA_STATUS_RESOURCE_LIMIT; }
    const size_t bytes = fread(gba->image, 1, PXA_GBA_IMAGE_BYTES, file);
    const int tail = fgetc(file);
    const bool read_error = ferror(file) != 0;
    fclose(file);
    if (read_error) return PXA_STATUS_IO_ERROR;
    uint8_t digest[sizeof(approved)];
    if (bytes != PXA_GBA_IMAGE_BYTES || tail != EOF ||
        pxa_esp_mbedtls_sha256(gba->image, bytes, digest) != PXA_STATUS_OK ||
        memcmp(digest, approved, sizeof(approved))) return PXA_STATUS_DENIED;

    const size_t line = esp_cache_get_line_size_by_addr(gba->image);
    esp_paddr_t physical;
    mmu_target_t target;
    if (!line || esp_cache_msync(gba->image, (bytes + line - 1u) & ~(line - 1u),
            ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_TYPE_DATA) != ESP_OK ||
        esp_mmu_vaddr_to_paddr(gba->image, &physical, &target) != ESP_OK ||
        target != MMU_TARGET_PSRAM0 ||
        esp_mmu_map(physical, mapped_size, target, MMU_MEM_CAP_EXEC | MMU_MEM_CAP_READ | MMU_MEM_CAP_32BIT,
            ESP_MMU_MMAP_FLAG_PADDR_SHARED, &gba->executable) != ESP_OK) return PXA_STATUS_UNAVAILABLE;
    __asm__ volatile("fence.i" ::: "memory");
    _Static_assert(sizeof(*query) == sizeof(gba->executable), "Unsupported native entry ABI");
    memcpy(query, &gba->executable, sizeof(*query));
    return PXA_STATUS_OK;
}
#endif

static pxa_status_t init_gba(gba_context_t *gba, unsigned mode, const char *root) {
    pxa_gba_query_fn query = NULL;
#ifdef CONFIG_PXA_NATIVE_GBA_DYNAMIC
    if (mode != PXA_NATIVE_GBA_STATIC) {
        pxa_status_t status = load_gba_module(gba, root, &query);
        if (!status) mode = PXA_NATIVE_GBA_DYNAMIC;
        else if (mode == PXA_NATIVE_GBA_DYNAMIC ||
                 (status != PXA_STATUS_NOT_FOUND && status != PXA_STATUS_UNSUPPORTED)) return status;
    }
#else
    (void)root;
#endif
    if (!query) {
#ifdef CONFIG_PXA_NATIVE_GBA_STATIC
        if (mode == PXA_NATIVE_GBA_DYNAMIC) return PXA_STATUS_UNSUPPORTED;
        mode = PXA_NATIVE_GBA_STATIC;
        query = pxa_gba_query_backend;
#else
        return PXA_STATUS_UNSUPPORTED;
#endif
    }
    pxa_gba_backend_t backend = {0};
    query(&backend);
    if (backend.abi != PXA_NATIVE_GBA_ABI || !backend.state_bytes || backend.state_bytes > GBA_STATE_LIMIT ||
        !backend.open || !backend.step || !backend.battery) return PXA_STATUS_PROTOCOL_ERROR;
    gba->pages = (gba->rom_bytes + PXA_NATIVE_GBA_PAGE_SIZE - 1u) / PXA_NATIVE_GBA_PAGE_SIZE;
    gba->slot_count = gba->pages < GBA_CACHE_SLOTS ? gba->pages : GBA_CACHE_SLOTS;
    gba->cache = heap_caps_aligned_alloc(64, gba->slot_count * GBA_PACKET_STRIDE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    gba->state = heap_caps_calloc(1, backend.state_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!gba->cache || !gba->state) return PXA_STATUS_RESOURCE_LIMIT;
    const time_t now = time(NULL);
    pxa_gba_cartridge_t cartridge = {read_page, gba, gba->rom_bytes, now > 0 ? (uint64_t)now : 0};
    gba->scanning = true;
    const int32_t result = backend.open(gba->state, &cartridge);
    gba->scanning = false;
    if (result != 0) return PXA_STATUS_IO_ERROR;
    gba->battery = backend.battery(gba->state);
    gba->step = backend.step;
    ESP_LOGI("PxaNativeGba", "opened mode=%u state_bytes=%lu cache_pages=%lu crc=%08lx",
        mode, (unsigned long)backend.state_bytes, (unsigned long)gba->slot_count, (unsigned long)gba->crc);
    return PXA_STATUS_OK;
}

pxa_status_t pxa_esp_native_gba_open(pxa_runtime_t *runtime, pxa_component_t component,
    const pxa_message_view_t *message, const char *identity, const char *root) {
    static const char allowed[] = CONFIG_PXA_NATIVE_GBA_PUBLISHER ":" PXA_NATIVE_GBA_APP;
    if (strcmp(identity, allowed) || !*root) return PXA_STATUS_DENIED;
    if (message->opcode == PXA_NATIVE_GBA_PROBE) {
        if (message->payload.size || message->request_token) return PXA_STATUS_INVALID_ARGUMENT;
#if defined(CONFIG_PXA_NATIVE_GBA_STATIC) || defined(CONFIG_PXA_NATIVE_GBA_DYNAMIC)
        return PXA_STATUS_OK;
#else
        return PXA_STATUS_UNSUPPORTED;
#endif
    }
    if (message->opcode != PXA_NATIVE_GBA_OPEN || !message->request_token) return PXA_STATUS_UNSUPPORTED;
    const uint8_t *data = message->payload.data;
    if (message->payload.size != PXA_NATIVE_GBA_OPEN_BYTES || data[0] != PXA_NATIVE_GBA_ABI ||
        data[1] > PXA_NATIVE_GBA_DYNAMIC || data[2] || data[3])
        return PXA_STATUS_INVALID_ARGUMENT;
    const uint32_t size = pxa_read_u32(data + PXA_NATIVE_GBA_OPEN_ROM_BYTES);
    const pxa_handle64_t rom = pxa_read_u64(data + PXA_NATIVE_GBA_OPEN_ROM_HANDLE);
    if (size < 192 || size > PXA_NATIVE_GBA_ROM_MAX) return PXA_STATUS_INVALID_ARGUMENT;
    if (active) return PXA_STATUS_BUSY;
    pxa_resource_t file;
    pxa_status_t status = pxa_handle_get64(runtime, component, rom, PXA_RESOURCE_FILE, &file);
    if (status) return status;

    /* Reply is status, handle, CRC32 and the original 12 byte ROM title. */
    uint8_t reply[24];
    status = pxa_request_begin_reserved(runtime, component, message->request_token,
        PXA_NATIVE_GBA_SERVICE, PXA_NATIVE_GBA_OPEN, 0, sizeof(uint32_t) + sizeof(reply));
    if (status) return status;
    status = pxa_request_commit(runtime, component, message->request_token);
    pxa_handle64_t handle = 0;
    if (!status) {
        gba_context_t *gba = calloc(1, sizeof(*gba));
        if (!gba) status = PXA_STATUS_RESOURCE_LIMIT;
        else {
            gba->runtime = runtime;
            gba->component = component;
            gba->rom = rom;
            gba->rom_bytes = size;
            status = init_gba(gba, data[1], root);
            if (!status) {
                static const pxa_resource_ops_t ops = {.struct_size = sizeof(ops), .io = gba_io};
                const pxa_resource_t resource = {gba, &ops, close_gba};
                status = pxa_handle_open64(runtime, component, GBA_RESOURCE, 0, &resource, &handle);
            }
            if (!status) {
                active = gba;
                pxa_write_u64(reply, handle);
                pxa_write_u32(reply + 8, gba->crc);
                memcpy(reply + 12, gba->title, sizeof(gba->title));
            } else close_gba(gba);
        }
    }
    status = pxa_request_complete(runtime, component, message->request_token, status,
        handle ? reply : NULL, handle ? sizeof(reply) : 0);
    if (status) {
        if (handle) (void)pxa_handle_close64(runtime, component, handle);
        (void)pxa_request_cancel(runtime, component, message->request_token);
    }
    return PXA_STATUS_OK;
}

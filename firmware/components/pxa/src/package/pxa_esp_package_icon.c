#if defined(ESP_PLATFORM)
#include "sdkconfig.h"
#endif
#include "pxa_esp_package_icon.h"

#if defined(ESP_PLATFORM)

#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#include "esp_heap_caps.h"
#include "lvgl.h"
#include "src/misc/cache/instance/lv_image_cache.h"

#include "pxa_esp_package_store.h"

#define PXA_ESP_PACKAGE_MAX_ICON_DIMENSION 256u
#define PXA_ESP_PACKAGE_ASSET_PATH_BYTES \
    (PXA_ESP_PACKAGE_ROOT_BYTES + PXA_ESP_PACKAGE_ICON_PATH_BYTES)

typedef struct {
    lv_image_dsc_t descriptor;
    uint8_t bytes[];
} pxa_esp_package_icon_resource_t;

static void *icon_alloc(size_t size) {
    void *memory = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (memory == NULL) memory = heap_caps_malloc(size, MALLOC_CAP_8BIT);
    return memory;
}

static uint32_t read_big_endian_u32(const uint8_t *data) {
    return ((uint32_t)data[0] << 24) | ((uint32_t)data[1] << 16) |
           ((uint32_t)data[2] << 8) | (uint32_t)data[3];
}

static void release_icon(void *user_data) {
    pxa_esp_package_icon_resource_t *resource =
        (pxa_esp_package_icon_resource_t *)user_data;
    if (resource == NULL) return;
    lv_image_cache_drop(&resource->descriptor);
    heap_caps_free(resource);
}

pxa_host_icon_t pxa_esp_package_icon_default(void) {
    pxa_host_icon_t result;
    memset(&result, 0, sizeof(result));
    return result;
}

pxa_host_icon_t pxa_esp_package_icon_load(const char *root,
                                          const char *relative_path) {
    static const uint8_t png_signature[] = {
        0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a,
    };
    pxa_host_icon_t result;
    pxa_esp_package_icon_resource_t *resource = NULL;
    FILE *file = NULL;
    struct stat metadata;
    size_t size;
    uint32_t width;
    uint32_t height;
    lv_image_header_t decoded_header;
    char path[PXA_ESP_PACKAGE_ASSET_PATH_BYTES];
    int path_size;

    result = pxa_esp_package_icon_default();
    if (root == NULL || relative_path == NULL || root[0] == '\0' ||
        relative_path[0] == '\0') {
        return result;
    }
    path_size = snprintf(path, sizeof(path), "%s/%s", root, relative_path);
    if (path_size < 0 || (size_t)path_size >= sizeof(path)) return result;

    file = fopen(path, "rb");
    if (file == NULL || fstat(fileno(file), &metadata) != 0 ||
        !S_ISREG(metadata.st_mode) || metadata.st_size < 24 ||
        (uint64_t)metadata.st_size > PXA_ESP_PACKAGE_MAX_ICON_BYTES) {
        goto done;
    }
    size = (size_t)metadata.st_size;
    resource = icon_alloc(sizeof(*resource) + size);
    if (resource == NULL || fread(resource->bytes, 1, size, file) != size) {
        goto done;
    }
    if (memcmp(resource->bytes, png_signature, sizeof(png_signature)) != 0 ||
        memcmp(resource->bytes + 12, "IHDR", 4) != 0) {
        goto done;
    }
    width = read_big_endian_u32(resource->bytes + 16);
    height = read_big_endian_u32(resource->bytes + 20);
    if (width == 0 || height == 0 ||
        width > PXA_ESP_PACKAGE_MAX_ICON_DIMENSION ||
        height > PXA_ESP_PACKAGE_MAX_ICON_DIMENSION) {
        goto done;
    }

    memset(&resource->descriptor, 0, sizeof(resource->descriptor));
    resource->descriptor.header.magic = LV_IMAGE_HEADER_MAGIC;
    resource->descriptor.header.cf = LV_COLOR_FORMAT_RAW_ALPHA;
    resource->descriptor.header.w = width;
    resource->descriptor.header.h = height;
    resource->descriptor.data_size = size;
    resource->descriptor.data = resource->bytes;
    /* RAW_ALPHA requires a registered decoder for the embedded PNG data. Do
     * not hand an undecodable descriptor to the software renderer: its raw
     * color format has no pixel size and cannot be transformed safely. */
    if (lv_image_decoder_get_info(&resource->descriptor, &decoded_header) !=
        LV_RESULT_OK) {
        goto done;
    }
    result.image_dsc = &resource->descriptor;
    result.release = release_icon;
    result.release_context = resource;
    resource = NULL;

done:
    if (file != NULL) fclose(file);
    heap_caps_free(resource);
    return result;
}

#if defined(CONFIG_PXA_DOIT2_LCD_CLOCK_HZ)
#include "pxa_esp_icon_qoi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include <pthread.h>
#include "pxa_esp_record_seal.h"
#include "pxa/esp/pxa_esp_mbedtls.h"
#include "pxa/pxa_esp_storage.h"
#include "esp_log.h"
#include "esp_timer.h"
#include <errno.h>
#include <unistd.h>

/* Internal LittleFS only. A disposable 64-slot table, with at most four
 * bounded probes and no central index to rewrite at boot. Each slot holds
 * a 32-byte key, a device tag and a standard QOI payload. */
#define ICON_CACHE_DIR CONFIG_PXA_MOUNT_POINT "/PXA/cache/icons"
enum { ICON_SLOT_BYTES = 8192, ICON_HEADER_BYTES = 64, ICON_SLOT_COUNT = 64 };
#define LAUNCHER_INDEX_PATH ICON_CACHE_DIR "/desktop.idx"
enum { LAUNCHER_INDEX_SLOT = ICON_SLOT_COUNT, LAUNCHER_INDEX_LIMIT = 96 };
static const uint8_t icon_domain[] = "PXA.launcher-icon.v1";
static bool icon_directory(const char *name) {
    return mkdir(name, 0700) == 0 || errno == EEXIST;
}
/* LittleFS space accounting traverses allocation chains. Query once per
 * burst, then charge pessimistically for data blocks and metadata. */
typedef struct {
    uint64_t left;
    int64_t expires;
    bool ready;
} icon_budget_t;
static bool icon_write(icon_budget_t *budget, unsigned slot, const uint8_t *data, size_t length) {
    char path[sizeof(ICON_CACHE_DIR) + 16];
    static const char temporary[] = ICON_CACHE_DIR "/write.tmp";
    const int64_t now = esp_timer_get_time();
    if (!budget->ready || now >= budget->expires) {
        pxa_volume_info_t v;
        budget->ready = true;
        budget->left = 0;
        budget->expires = now + INT64_C(30000000);
        if (pxa_esp_storage_resolve_volume(CONFIG_PXA_MOUNT_POINT, &v) != PXA_STATUS_OK ||
            pxa_esp_storage_refresh_volume(v.mount_epoch) != PXA_STATUS_OK ||
            pxa_esp_storage_volume(v.mount_epoch, &v) != PXA_STATUS_OK ||
            !(v.space_known & PXA_VOLUME_FREE_KNOWN) || v.free_bytes <= 1536u * 1024u ||
            !icon_directory(CONFIG_PXA_MOUNT_POINT "/PXA") ||
            !icon_directory(CONFIG_PXA_MOUNT_POINT "/PXA/cache") || !icon_directory(ICON_CACHE_DIR))
            return false;
        budget->left = v.free_bytes - 1536u * 1024u;
    }
    const size_t charge = length + 2u * ICON_SLOT_BYTES;
    if (budget->left < charge) return false;
    budget->left -= charge;
    if (slot == LAUNCHER_INDEX_SLOT) strcpy(path, LAUNCHER_INDEX_PATH);
    else snprintf(path, sizeof(path), ICON_CACHE_DIR "/%02x.icn", slot);
    FILE *file = fopen(temporary, "wb");
    if (!file) return false;
    bool ok = fwrite(data, 1, length, file) == length;
    if (fclose(file) != 0) ok = false;
    if (ok && rename(temporary, path) == 0) return true;
    (void)unlink(temporary);
    return false;
}

/* A bounded write-behind queue. Jobs own their encoded bytes and never
 * refer to LVGL objects, removable files or a live package entry. */
typedef struct {
    uint8_t *data;
    size_t length;
    unsigned slot;
} icon_job_t;
enum { ICON_QUEUE_LIMIT = 12 };
static pthread_mutex_t icon_lock = PTHREAD_MUTEX_INITIALIZER;
static icon_job_t jobs[ICON_QUEUE_LIMIT];
static unsigned queue_head, queue_count;
static TaskHandle_t writer;
static uint64_t writing;
static void icon_writer(void *unused) {
    (void)unused;
    icon_budget_t budget = {0};
    unsigned saved = 0, skipped = 0;
    for (;;) {
        pthread_mutex_lock(&icon_lock);
        if (!queue_count) {
            pthread_mutex_unlock(&icon_lock);
            if (ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(750))) continue;
            pthread_mutex_lock(&icon_lock);
            if (queue_count) {
                pthread_mutex_unlock(&icon_lock);
                continue;
            }
            writer = NULL;
            pthread_mutex_unlock(&icon_lock);
            break;
        }
        const icon_job_t job = jobs[queue_head];
        queue_head = (queue_head + 1) % ICON_QUEUE_LIMIT;
        --queue_count;
        pthread_mutex_unlock(&icon_lock);
        if (icon_write(&budget, job.slot, job.data, job.length))
            ++saved;
        else
            ++skipped;
        heap_caps_free(job.data);
        pthread_mutex_lock(&icon_lock);
        if (job.slot != LAUNCHER_INDEX_SLOT) writing &= ~(UINT64_C(1) << job.slot);
        pthread_mutex_unlock(&icon_lock);
        vTaskDelay(1);
    }
    ESP_LOGI("PxaIcon", "cache writes=%u skipped=%u", saved, skipped);
    vTaskDeleteWithCaps(NULL);
}
static bool queue_icon(unsigned slot, uint8_t *data, size_t length) {
    pthread_mutex_lock(&icon_lock);
    const uint64_t bit = slot == LAUNCHER_INDEX_SLOT ? 0 : UINT64_C(1) << slot;
    if (!bit) {
        for (unsigned i = 0; i < queue_count; ++i) {
            icon_job_t *job = &jobs[(queue_head + i) % ICON_QUEUE_LIMIT];
            if (job->slot != slot) continue;
            heap_caps_free(job->data);
            *job = (icon_job_t){data, length, slot};
            pthread_mutex_unlock(&icon_lock);
            return true;
        }
    }
    bool ok = queue_count < ICON_QUEUE_LIMIT && !(writing & bit);
    if (ok && !writer) {
        ok = xTaskCreateWithCaps(icon_writer, "pxa_icon", 6144, NULL, 1, &writer,
                                 MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) == pdPASS;
        if (!ok) writer = NULL;
    }
    if (ok) {
        writing |= bit;
        jobs[(queue_head + queue_count++) % ICON_QUEUE_LIMIT] = (icon_job_t){data, length, slot};
        xTaskNotifyGive(writer);
    }
    pthread_mutex_unlock(&icon_lock);
    return ok;
}

/* Each caller owns its miss-to-fill pairing. Boot prefill and the reader
 * may run concurrently, but neither can commit the other's pending slot. */
typedef struct {
    uint8_t pending_key[32];
    int pending_slot;
    int64_t miss_start, total_us;
    unsigned hits, fills, bytes_total;
    uint8_t *scratch; /* owned by the reader, never transferred to the writer */
} icon_lookup_t;

static bool thumbnail_access(icon_lookup_t *lookup, const uint8_t manifest[32], const char *relative,
                             uint8_t *pixels, uint32_t side, uint32_t stride, bool save) {
    if (!pixels || !side || side > 64 || stride < 4 * side) return false;
    const int64_t started = esp_timer_get_time();
    if (!save) lookup->pending_slot = -1;
    uint8_t binding[33 + PXA_ESP_PACKAGE_ICON_PATH_BYTES], key[32];
    size_t len = strnlen(relative, PXA_ESP_PACKAGE_ICON_PATH_BYTES);
    if (len >= PXA_ESP_PACKAGE_ICON_PATH_BYTES) return false;
    memcpy(binding, manifest, 32);
    binding[32] = (uint8_t)side;
    memcpy(binding + 33, relative, len);
    if (pxa_esp_mbedtls_sha256(binding, 33 + len, key) != PXA_STATUS_OK) return false;
    const pxa_bytes_t purpose = {icon_domain, sizeof(icon_domain) - 1}, id = {key, 32};
    uint8_t *data = !save && lookup->scratch ? lookup->scratch :
        heap_caps_malloc(ICON_SLOT_BYTES, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!data) return false;
    bool ok = false;
    size_t bytes = 0;
    if (save) {
        if (lookup->pending_slot < 0 || memcmp(key, lookup->pending_key, 32)) goto done;
        const unsigned slot = (unsigned)lookup->pending_slot;
        lookup->pending_slot = -1;
        bytes = icon_qoi_encode(pixels, side, stride, data + ICON_HEADER_BYTES,
                                ICON_SLOT_BYTES - ICON_HEADER_BYTES);
        memcpy(data, key, 32);
        if (bytes && pxa_esp_record_seal(purpose, id, (pxa_bytes_t){data + ICON_HEADER_BYTES, bytes},
                                         data + 32) == PXA_STATUS_OK)
            ok = queue_icon(slot, data, ICON_HEADER_BYTES + bytes);
        if (ok) data = NULL; /* the writer owns the buffer */
    } else {
        int victim = -1;
        pthread_mutex_lock(&icon_lock);
        const uint64_t in_flight = writing;
        pthread_mutex_unlock(&icon_lock);
        for (unsigned i = 0; i < 4; ++i) {
            const unsigned slot = (key[0] + i * (key[1] | 1u)) & (ICON_SLOT_COUNT - 1u);
            if (in_flight & (UINT64_C(1) << slot)) continue;
            char path[sizeof(ICON_CACHE_DIR) + 16];
            snprintf(path, sizeof(path), ICON_CACHE_DIR "/%02x.icn", slot);
            FILE *file = fopen(path, "rb");
            if (!file) {
                if (errno != ENOENT) goto done;
                victim = (int)slot;
                break;
            }
            const size_t got = fread(data, 1, ICON_SLOT_BYTES, file);
            const bool complete = !ferror(file) && (got < ICON_SLOT_BYTES || fgetc(file) == EOF);
            fclose(file);
            if (got >= 32 && memcmp(data, key, 32)) continue;
            victim = (int)slot;
            if (!complete || got <= ICON_HEADER_BYTES) break;
            bytes = got - ICON_HEADER_BYTES;
            ok = pxa_esp_record_verify(purpose, id, (pxa_bytes_t){data + ICON_HEADER_BYTES, bytes},
                                       data + 32) == PXA_STATUS_OK &&
                 icon_qoi_decode(data + ICON_HEADER_BYTES, bytes, pixels, side, stride);
            break;
        }
        if (!ok) {
            lookup->pending_slot = victim >= 0 ? victim : (int)(key[0] & (ICON_SLOT_COUNT - 1u));
            memcpy(lookup->pending_key, key, 32);
            lookup->miss_start = started;
        }
    }
done:
    if (data && data != lookup->scratch) heap_caps_free(data);
    if (ok) {
        if (save)
            ++lookup->fills;
        else
            ++lookup->hits;
        lookup->bytes_total += (unsigned)bytes;
        lookup->total_us += esp_timer_get_time() - (save ? lookup->miss_start : started);
        if (lookup->hits + lookup->fills == 1 || lookup->hits + lookup->fills == 6 || lookup->hits + lookup->fills == 12)
            ESP_LOGI("PxaIcon", "%u px hits=%u fills=%u bytes=%u time_us=%ld", (unsigned)side, lookup->hits,
                     lookup->fills, lookup->bytes_total, (long)lookup->total_us);
    }
    return ok;
}

static bool thumbnail(const uint8_t manifest[32], const char *relative, uint8_t *pixels,
                      uint32_t side, uint32_t stride, bool save) {
    static icon_lookup_t owner = {.pending_slot = -1};
    return thumbnail_access(&owner, manifest, relative, pixels, side, stride, save);
}

bool pxa_host_launcher_thumbnail(const char *identity, const char *relative, uint8_t *pixels,
                                 uint32_t side, uint32_t stride, bool save) {
    pxa_esp_package_icon_source_t source;
    if (!identity || !relative || !*relative ||
        !pxa_esp_package_store_icon_source(identity, PXA_ESP_PACKAGE_ICON_INSTALLED, &source) ||
        !source.cacheable || (source.declared_only && strcmp(relative, source.relative_path)))
        return false;

    return thumbnail(source.manifest_sha256, relative, pixels, side, stride, save);
}

#include "pxa_esp_launcher_index.inc"
#include "pxa_esp_launcher_reader.inc"
#endif

#endif /* ESP_PLATFORM */

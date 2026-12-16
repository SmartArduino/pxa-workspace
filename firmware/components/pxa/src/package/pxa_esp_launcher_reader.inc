/* Single-flight, demand-driven reader. Nothing here owns a widget, borrows
 * an installation entry, or calls an LVGL decoder off the UI thread. */
#include "pxa_esp_launcher_png.h"

typedef struct {
    char identity[PXA_HOST_PACKAGE_ID_MAX];
    char relative[PXA_ESP_PACKAGE_ICON_PATH_BYTES];
    uint8_t digest[32];
    uint32_t side;
    bool preview_only, cancelled, done, ok;
    uint8_t pixels[];
} launcher_read_t;
static pthread_mutex_t reader_lock = PTHREAD_MUTEX_INITIALIZER;
static TaskHandle_t reader_task;
static launcher_read_t *reader_job;

static bool read_launcher_pixels(launcher_read_t *job, icon_lookup_t *lookup) {
    const uint32_t stride = 4 * job->side;
    pxa_esp_package_icon_source_t source;
    if (job->preview_only)
        return thumbnail_access(lookup, job->digest, job->relative, job->pixels, job->side, stride, false);
    if (!pxa_esp_package_store_icon_source(job->identity, PXA_ESP_PACKAGE_ICON_INSTALLED, &source) ||
        (source.declared_only && strcmp(job->relative, source.relative_path))) return false;
    if (source.cacheable && thumbnail_access(lookup, source.manifest_sha256, job->relative,
                                             job->pixels, job->side, stride, false)) return true;
    char path[PXA_ESP_PACKAGE_ASSET_PATH_BYTES];
    int len = snprintf(path, sizeof(path), "%s/%s", source.root, job->relative);
    if (len < 0 || len >= (int)sizeof(path) || !launcher_png(path, job->pixels, job->side)) return false;
    /* An update or unmount can race a slow PNG read. Never commit a raster
     * under the old manifest when the installation has been replaced. */
    pxa_esp_package_icon_source_t current;
    if (!pxa_esp_package_store_icon_source(job->identity, PXA_ESP_PACKAGE_ICON_INSTALLED, &current) ||
        strcmp(current.root, source.root) || memcmp(current.manifest_sha256, source.manifest_sha256, 32) ||
        (current.declared_only && strcmp(job->relative, current.relative_path))) return false;
    if (source.cacheable && current.cacheable)
        (void)thumbnail_access(lookup, source.manifest_sha256, job->relative, job->pixels,
                               job->side, stride, true);
    return true;
}

static void launcher_reader(void *arg) {
    (void)arg;
    icon_lookup_t lookup = {.pending_slot = -1};
    for (;;) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(500));
        pthread_mutex_lock(&reader_lock);
        launcher_read_t *job = reader_job;
        if (!job || job->done) {
            reader_task = NULL;
            pthread_mutex_unlock(&reader_lock);
            break;
        }
        const bool skip = job->cancelled;
        lookup.scratch = job->pixels + 4 * job->side * job->side;
        pthread_mutex_unlock(&reader_lock);
        const bool ok = !skip && read_launcher_pixels(job, &lookup);
        pthread_mutex_lock(&reader_lock);
        if (job->cancelled) {
            heap_caps_free(job);
            reader_job = NULL;
        } else {
            job->ok = ok;
            job->done = true;
        }
        pthread_mutex_unlock(&reader_lock);
    }
    vTaskDeleteWithCaps(NULL);
}

/* Only the UI owner can consume/discard a completed job. While the worker
 * is reading, cancellation sets a flag and never waits for storage. */
int pxa_host_launcher_poll(const char *identity, const char *relative,
                           const pxa_launcher_preview_t *row, uint32_t side, const uint8_t **pixels) {
    if (side && (!pixels || side > 64 || !relative || !*relative ||
        strlen(relative) >= PXA_ESP_PACKAGE_ICON_PATH_BYTES ||
        (!row && (!identity || strlen(identity) >= PXA_HOST_PACKAGE_ID_MAX)))) return -1;
    int result = 0;
    pthread_mutex_lock(&reader_lock);
    launcher_read_t *job = reader_job;
    if (job) {
        bool match = side == job->side && !job->cancelled && job->preview_only == (row != NULL) &&
            !strcmp(job->relative, relative) &&
            (row ? !memcmp(job->digest, row->manifest_sha256, 32) : !strcmp(job->identity, identity));
        if (!job->done) {
            if (!match) job->cancelled = true;
            goto out;
        }
        if (match) {
            *pixels = job->ok ? job->pixels : NULL;
            result = job->ok ? 1 : -1;
            goto out;
        }
        if (job->side != side) {
            heap_caps_free(job);
            job = NULL;
        }
        reader_job = NULL;
    }
    if (!side) goto out;
    if (!job)
        job = heap_caps_malloc(sizeof(*job) + side * side * 4 + ICON_SLOT_BYTES,
                               MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!job) { result = -1; goto out; }
    memset(job, 0, sizeof(*job));
    job->side = side;
    job->preview_only = row != NULL;
    if (row) memcpy(job->digest, row->manifest_sha256, sizeof(job->digest));
    else strcpy(job->identity, identity);
    strcpy(job->relative, relative);
    if (!reader_task && xTaskCreateWithCaps(launcher_reader, "pxa_icon_read", 9216, NULL, 1,
            &reader_task, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) != pdPASS) {
        reader_task = NULL;
        heap_caps_free(job);
        result = -1;
        goto out;
    }
    reader_job = job;
    xTaskNotifyGive(reader_task);
out:
    pthread_mutex_unlock(&reader_lock);
    return result;
}

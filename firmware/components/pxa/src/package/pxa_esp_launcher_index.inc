/* Included by the GameKit icon cache. Like a thumbnail, this index can be
 * discarded at any time. No file named by an index entry is ever opened. */
typedef struct {
    uint8_t tag[PXA_ESP_RECORD_TAG_BYTES];
    pxa_launcher_preview_t rows[];
} launcher_index_t;
typedef struct {
    pxa_volume_id_t volume, device;
    char locale[64];
} launcher_binding_t;
_Static_assert(LAUNCHER_INDEX_LIMIT * sizeof(pxa_launcher_preview_t) <= 65536, "MAC payload limit");
static const uint8_t index_domain[] = "PXA.launcher-preview.v1";
static const pxa_bytes_t index_purpose = {index_domain, sizeof(index_domain) - 1};
static launcher_index_t *preview;
static size_t preview_count;
static uint8_t last_tag[PXA_ESP_RECORD_TAG_BYTES];
static uint64_t scanned_epoch;
static bool scan_ok;

void pxa_host_launcher_scan_finished(uint64_t epoch, bool success) {
    pthread_mutex_lock(&icon_lock);
    scanned_epoch = epoch;
    scan_ok = success;
    pthread_mutex_unlock(&icon_lock);
}

static void drop_preview(void) {
    heap_caps_free(preview);
    preview = NULL;
    preview_count = 0;
}

static void read_preview(pxa_bytes_t binding) {
    const size_t limit = sizeof(*preview) + LAUNCHER_INDEX_LIMIT * sizeof(*preview->rows);
    FILE *file = fopen(LAUNCHER_INDEX_PATH, "rb");
    if (!file) return;
    launcher_index_t *index = heap_caps_malloc(limit, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!index) { fclose(file); return; }
    const size_t bytes = fread(index, 1, limit, file);
    const bool complete = fgetc(file) == EOF && !ferror(file);
    fclose(file);
    if (!complete || bytes <= sizeof(*index) || (bytes - sizeof(*index)) % sizeof(*index->rows))
        goto reject;
    const pxa_bytes_t payload = {(const uint8_t *)index->rows, bytes - sizeof(*index)};
    if (pxa_esp_record_verify(index_purpose, binding, payload, index->tag) != PXA_STATUS_OK)
        goto reject;
    const size_t count = payload.size / sizeof(*index->rows);
    for (size_t i = 0; i < count; ++i) {
        const pxa_launcher_preview_t *r = &index->rows[i];
        if (!r->app_id[0] || r->app_id[sizeof(r->app_id)-1] ||
            r->name[sizeof(r->name)-1] || r->icon_path[sizeof(r->icon_path)-1]) goto reject;
    }
    memcpy(last_tag, index->tag, sizeof(last_tag));
    preview = index;
    preview_count = count;
    ESP_LOGI("PxaIcon", "Desktop preview loaded: %u apps", (unsigned)count);
    return;
reject:
    heap_caps_free(index);
}

void pxa_host_launcher_sync(const char *locale, size_t count, void *context, pxa_launcher_row_fn row) {
    static bool initial = true;
    static launcher_binding_t previous;
    const bool first = initial;
    initial = false;
    pxa_volume_info_t v;
    if (pxa_esp_storage_resolve_volume(CONFIG_PXA_MOUNT_POINT "/sdcard", &v) != PXA_STATUS_OK ||
        !(v.capabilities & PXA_VOLUME_REMOVABLE) || !locale || strlen(locale) >= sizeof(previous.locale)) {
        drop_preview();
        return;
    }
    launcher_binding_t id = {.volume = v.id, .device = v.device_id};
    strcpy(id.locale, locale);
    const pxa_bytes_t binding = {(const uint8_t *)&id, sizeof(id)};
    if (memcmp(&id, &previous, sizeof(id))) {
        drop_preview();
        previous = id;
    }
    pthread_mutex_lock(&icon_lock);
    const bool finished = scanned_epoch == v.mount_epoch;
    const bool success = scan_ok;
    pthread_mutex_unlock(&icon_lock);
    if (!finished) {
        if (first && !count) read_preview(binding);
        return;
    }
    drop_preview();
    if (!success) return;
    /* Even an empty successful scan supersedes an old snapshot. */
    const size_t n = count < LAUNCHER_INDEX_LIMIT ? count : LAUNCHER_INDEX_LIMIT;
    launcher_index_t *index = heap_caps_calloc(1, sizeof(*index) + n * sizeof(*index->rows),
                                               MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!index) return;
    size_t used = 0;
    for (size_t i = 0; i < n; ++i) {
        pxa_launcher_preview_t *r = &index->rows[used];
        memset(r, 0, sizeof(*r));
        const char *identity = row(context, i, r);
        pxa_esp_package_icon_source_t source;
        if (!identity || !r->icon_path[0] ||
            !pxa_esp_package_store_icon_source(identity, PXA_ESP_PACKAGE_ICON_INSTALLED, &source) ||
            !source.cacheable || (source.declared_only && strcmp(source.relative_path, r->icon_path)))
            continue;
        memcpy(r->manifest_sha256, source.manifest_sha256, sizeof(r->manifest_sha256));
        ++used;
    }
    const pxa_bytes_t payload = {(const uint8_t *)index->rows, used * sizeof(*index->rows)};
    uint8_t tag[PXA_ESP_RECORD_TAG_BYTES];
    if (pxa_esp_record_seal(index_purpose, binding, payload, tag) == PXA_STATUS_OK &&
        memcmp(tag, last_tag, sizeof(tag))) {
        memcpy(index->tag, tag, sizeof(tag));
        if (queue_icon(LAUNCHER_INDEX_SLOT, (uint8_t *)index, sizeof(*index) + payload.size)) {
            memcpy(last_tag, tag, sizeof(tag));
            ESP_LOGI("PxaIcon", "Desktop index queued: %u apps", (unsigned)used);
            return;
        }
    }
    heap_caps_free(index);
}

size_t pxa_host_launcher_preview_count(void) { return preview_count; }
const pxa_launcher_preview_t *pxa_host_launcher_preview(size_t index) {
    return index < preview_count ? &preview->rows[index] : NULL;
}
bool pxa_host_launcher_preview_icon(size_t index, uint8_t *pixels, uint32_t side, uint32_t stride) {
    const pxa_launcher_preview_t *r = pxa_host_launcher_preview(index);
    return r && thumbnail(r->manifest_sha256, r->icon_path, pixels, side, stride, false);
}

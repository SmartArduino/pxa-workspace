/* Run the board's boot index against a disposable filesystem. The MAC test
 * double covers the exact binding and record. Production uses the device key. */
#include <assert.h>
#include <openssl/evp.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "pxa_esp_package_store.h"
#include "pxa_esp_record_seal.h"
#include "pxa/pxa_esp_storage.h"
#define ESP_PLATFORM 1
#define CONFIG_PXA_DOIT2_LCD_CLOCK_HZ 1
#include "pxa/pxa_host.h"

#define CONFIG_PXA_MOUNT_POINT "/test"
#define LAUNCHER_INDEX_PATH "desktop.idx"
#define ESP_LOGI(...) ((void)0)
#define heap_caps_malloc(n, flags) malloc(n)
#define heap_caps_calloc(n, len, flags) calloc(n, len)
#define heap_caps_free free
enum { LAUNCHER_INDEX_LIMIT = 96, LAUNCHER_INDEX_SLOT = 64 };
static pthread_mutex_t icon_lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned writes;
static bool reject_queue;
static pxa_volume_info_t volume = {.mount_epoch = 1, .capabilities = PXA_VOLUME_REMOVABLE};
pxa_status_t pxa_esp_storage_resolve_volume(const char *path, pxa_volume_info_t *out) {
    assert(!strcmp(path, "/test/sdcard"));
    *out = volume;
    return PXA_STATUS_OK;
}
pxa_status_t pxa_esp_record_seal(pxa_bytes_t purpose, pxa_bytes_t id, pxa_bytes_t data, uint8_t tag[32]) {
    EVP_MD_CTX *ctx = EVP_MD_CTX_new();
    unsigned n = 0;
    assert(ctx && EVP_DigestInit_ex(ctx, EVP_sha256(), NULL) == 1);
    assert(EVP_DigestUpdate(ctx, purpose.data, purpose.size) == 1);
    assert(EVP_DigestUpdate(ctx, id.data, id.size) == 1);
    assert(EVP_DigestUpdate(ctx, data.data, data.size) == 1);
    assert(EVP_DigestFinal_ex(ctx, tag, &n) == 1 && n == 32);
    EVP_MD_CTX_free(ctx);
    return PXA_STATUS_OK;
}
pxa_status_t pxa_esp_record_verify(pxa_bytes_t purpose, pxa_bytes_t id, pxa_bytes_t data, const uint8_t tag[32]) {
    uint8_t actual[32];
    pxa_esp_record_seal(purpose, id, data, actual);
    return memcmp(actual, tag, 32) ? PXA_STATUS_DENIED : PXA_STATUS_OK;
}
bool pxa_esp_package_store_icon_source(const char *id, pxa_esp_package_icon_variant_t type,
                                       pxa_esp_package_icon_source_t *source) {
    assert(!strcmp(id, "test") && type == PXA_ESP_PACKAGE_ICON_INSTALLED);
    *source = (pxa_esp_package_icon_source_t){.cacheable = true, .manifest_sha256 = {9}};
    return true;
}
static bool queue_icon(unsigned slot, uint8_t *data, size_t len) {
    assert(slot == LAUNCHER_INDEX_SLOT);
    if (reject_queue) return false;
    FILE *f = fopen(LAUNCHER_INDEX_PATH, "wb");
    assert(f && fwrite(data, 1, len, f) == len && !fclose(f));
    free(data);
    ++writes;
    return true;
}
static bool thumbnail(const uint8_t hash[32], const char *path, uint8_t *p,
                      uint32_t side, uint32_t stride, bool save) {
    (void)p;
    assert(hash[0] == 9 && !strcmp(path, "icon.png") && side == 42 && stride == 168 && !save);
    return true;
}
#include "pxa_esp_launcher_index.inc"

static const char *test_row(void *context, size_t index, pxa_launcher_preview_t *row) {
    (void)context;
    if (index == 1) return NULL;
    snprintf(row->app_id, sizeof(row->app_id), "app%u", (unsigned)index);
    strcpy(row->icon_path, "icon.png");
    return "test";
}
int main(void) {
    launcher_binding_t key = {.locale = "zh-CN"};
    const pxa_bytes_t binding = {(const uint8_t *)&key, sizeof(key)};
    remove(LAUNCHER_INDEX_PATH);
    pxa_host_launcher_sync(key.locale, 0, NULL, test_row);
    assert(!pxa_host_launcher_preview_count() && !writes);
    pxa_host_launcher_scan_finished(1, true);
    reject_queue = true;
    pxa_host_launcher_sync(key.locale, 3, NULL, test_row);
    assert(!writes);
    reject_queue = false;
    pxa_host_launcher_sync(key.locale, 3, NULL, test_row);
    pxa_host_launcher_sync(key.locale, 3, NULL, test_row);
    assert(writes == 1);
    read_preview(binding);
    assert(pxa_host_launcher_preview_count() == 2);
    assert(!strcmp(pxa_host_launcher_preview(1)->app_id, "app2"));
    assert(pxa_host_launcher_preview_icon(1, NULL, 42, 168));
    assert(!pxa_host_launcher_preview(2) && !pxa_host_launcher_preview_icon(2, NULL, 42, 168));
    pxa_host_launcher_scan_finished(1, false);
    pxa_host_launcher_sync(key.locale, 0, NULL, test_row);
    assert(!pxa_host_launcher_preview_count() && writes == 1);
    key.volume.bytes[0] ^= 1;
    read_preview(binding);
    assert(!pxa_host_launcher_preview_count());
    key.volume.bytes[0] ^= 1;
    key.locale[0] = 'x';
    read_preview(binding);
    assert(!pxa_host_launcher_preview_count());
    key.locale[0] = 'z';
    FILE *f = fopen(LAUNCHER_INDEX_PATH, "r+b");
    assert(f && !fseek(f, 36, SEEK_SET) && fputc(1, f) == 1 && !fclose(f));
    read_preview(binding);
    assert(!pxa_host_launcher_preview_count());
    pxa_host_launcher_scan_finished(1, true);
    pxa_host_launcher_sync(key.locale, 200, NULL, test_row);
    read_preview(binding);
    assert(pxa_host_launcher_preview_count() == LAUNCHER_INDEX_LIMIT - 1);
    drop_preview();
    f = fopen(LAUNCHER_INDEX_PATH, "ab");
    assert(f && fputc(1, f) == 1 && !fclose(f));
    read_preview(binding);
    assert(!pxa_host_launcher_preview_count());
    pxa_host_launcher_sync(key.locale, 0, NULL, test_row);
    read_preview(binding);
    assert(!pxa_host_launcher_preview_count());
    assert(!remove(LAUNCHER_INDEX_PATH));
    puts("Launcher preview binding, corruption, handoff, retry and write suppression passed");
}

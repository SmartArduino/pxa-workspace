/* Deterministic scheduler for the GameKit reader. Run a pending task only
 * when requested, so cancellation and cross-generation handoff are testable. */
#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "pxa_esp_package_store.h"
#define ESP_PLATFORM 1
#define CONFIG_PXA_DOIT2_LCD_CLOCK_HZ 1
#include "pxa_esp_package_icon.h"
#define ICON_SLOT_BYTES 8192
#define PXA_ESP_PACKAGE_MAX_ICON_DIMENSION 256u
#define PXA_ESP_PACKAGE_ASSET_PATH_BYTES 417
#define heap_caps_free free
#define heap_caps_malloc(n, caps) malloc(n)
static uint32_t read_big_endian_u32(const uint8_t *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}
typedef struct { int pending_slot; uint8_t *scratch; } icon_lookup_t;
static unsigned sources, fills;
static bool change_source;
bool pxa_esp_package_store_icon_source(const char *id, pxa_esp_package_icon_variant_t variant,
                                       pxa_esp_package_icon_source_t *out) {
    ++sources;
    assert(id && variant == PXA_ESP_PACKAGE_ICON_INSTALLED);
    *out = (pxa_esp_package_icon_source_t){.root = ".", .cacheable = true};
    if (change_source) out->manifest_sha256[0] = (uint8_t)sources;
    return true;
}
static bool thumbnail_access(icon_lookup_t *lookup, const uint8_t hash[32], const char *relative,
                             uint8_t *pixels, uint32_t side, uint32_t stride, bool save) {
    assert(relative && lookup->scratch == pixels + side * stride);
    if (save) ++fills;
    if (hash[0] == 99) memset(pixels, 0x31, side * stride);
    return hash[0] == 99;
}
typedef void *TaskHandle_t;
#define pdPASS 1
#define pdTRUE 1
#define xTaskCreateWithCaps(fn, name, size, arg, pri, task, caps) (*(task) = (void*)1, pdPASS)
#define ulTaskNotifyTake(clear, delay) ((void)0)
#define xTaskNotifyGive(task) ((void)(task))
#define vTaskDeleteWithCaps(task) ((void)0)
#include "pxa_esp_launcher_reader.inc"

int main(void) {
    /* Two RGBA pixels: opaque red followed by transparent green. */
    static const uint8_t png[] = {
        137, 80, 78, 71, 13, 10, 26, 10, 0, 0, 0, 13, 73, 72, 68, 82,
        0, 0, 0, 2, 0, 0, 0, 1, 8, 6, 0, 0, 0, 244, 34, 127,
        138, 0, 0, 0, 15, 73, 68, 65, 84, 120, 156, 99, 248, 207, 192, 240,
        31, 8, 25, 0, 15, 249, 2, 254, 45, 71, 129, 244, 0, 0, 0, 0,
        73, 69, 78, 68, 174, 66, 96, 130};
    const char *path = "thumb.png";
    FILE *file = fopen(path, "wb");
    assert(file && fwrite(png, 1, sizeof(png), file) == sizeof(png) && !fclose(file));
    uint8_t image[64 * 64 * 4];
    assert(launcher_png(path, image, 1));
    assert(!memcmp(image, (const uint8_t[]){0, 0, 255, 128}, 4));
    assert(launcher_png(path, image, 4));
    assert(image[3] == 0 && image[4*4+3] == 255 && image[7*4+3] == 0);
    assert(!launcher_png(path, image, 65));
    const uint8_t *p = NULL;
    assert(!pxa_host_launcher_poll("a", path, NULL, 42, &p));
    assert(!pxa_host_launcher_poll(NULL, NULL, NULL, 0, NULL));
    launcher_reader(NULL);
    assert(!reader_job && !reader_task && !sources);
    assert(!pxa_host_launcher_poll("b", path, NULL, 42, &p));
    launcher_reader(NULL);
    assert(pxa_host_launcher_poll("b", path, NULL, 42, &p) == 1);
    assert(p && fills == 1 && sources == 2);
    const uint8_t *first = p;
    pxa_launcher_preview_t preview_row = {.manifest_sha256 = {99}};
    assert(!pxa_host_launcher_poll(NULL, path, &preview_row, 42, &p));
    launcher_reader(NULL);
    assert(pxa_host_launcher_poll(NULL, path, &preview_row, 42, &p) == 1);
    assert(p == first && p[0] == 0x31 && sources == 2);
    change_source = true;
    assert(!pxa_host_launcher_poll("c", path, NULL, 42, &p));
    launcher_reader(NULL);
    assert(pxa_host_launcher_poll("c", path, NULL, 42, &p) == -1 && fills == 1);
    assert(!pxa_host_launcher_poll(NULL, NULL, NULL, 0, NULL) && !reader_job);
    file = fopen(path, "wb");
    assert(file && fwrite(png, 1, 32, file) == 32 && !fclose(file));
    assert(!launcher_png(path, image, 42));
    assert(!remove(path));
    puts("Launcher reader: async cancel, buffer reuse, preview isolation, PNG alpha and source changes passed");
}

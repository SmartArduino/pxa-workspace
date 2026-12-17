// SPDX-License-Identifier: Apache-2.0
#include "esp_littlefs.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include "pxa/pxa_esp_security.h"
#include "pxa/pxa_esp_storage.h"
#include "pxa/pxa_embed.h"
#ifdef EXAMPLE_PRODUCT
#include "pxa/pxa_product.h"
#endif

/* Replace this block with the product's existing display, input and tick.
 * This board-independent build example has a display sink, no physical panel. */
enum { WIDTH = 320, HEIGHT = 240 };
static uint32_t tick_ms(void) { return (uint32_t)(esp_timer_get_time() / 1000); }
static void flush(lv_display_t *d, const lv_area_t *area, uint8_t *pixels) {
    (void)area;
    (void)pixels;
    lv_display_flush_ready(d);
}
static bool start_display(void *context) {
    (void)context;
    static uint32_t lines[WIDTH * 12];
    lv_init();
    lv_tick_set_cb(tick_ms);
    lv_display_t *d = lv_display_create(WIDTH, HEIGHT);
    if (!d) return false;
    lv_display_set_flush_cb(d, flush);
    lv_display_set_buffers(d, lines, NULL, sizeof(lines), LV_DISPLAY_RENDER_MODE_PARTIAL);
    return true;
}

#ifdef EXAMPLE_PRODUCT
static lv_display_t *display(void *ctx) { (void)ctx; return lv_display_get_default(); }
static void profile(void *ctx, pxsys_display_profile_t *out) {
    (void)ctx;
    pxsys_display_profile_init(out, WIDTH, HEIGHT);
}
/* This example runs the only LVGL loop in app_main and uses LVGL's mutex. */
static bool lock(void *ctx, uint32_t ms) { (void)ctx; (void)ms; lv_lock(); return true; }
static void unlock(void *ctx) { (void)ctx; lv_unlock(); }
static bool start_pxa(void) {
    static const pxa_board_port_t board = {
        .struct_size = sizeof(board), .initialize = start_display, .display = display,
        .display_profile = profile, .lock_display = lock, .unlock_display = unlock,
    };
    pxa_product_profile_t product;
    pxa_product_profile_init(&product);
    return pxa_product_start(&product, &board);
}
#else
#ifdef EXAMPLE_EMBED
/* Replace this one-file inbox with the product picker. The native installer
 * still verifies the package and prompts for approval before committing. */
static void select_file(void *context) {
    (void)context;
    pxa_operation_id_t id;
    pxa_status_t status = pxa_apps_install_file(CONFIG_PXA_MOUNT_POINT "/inbox/example.pxa", &id);
    if (status != PXA_STATUS_OK) ESP_LOGW("example", "Install rejected (%ld)", (long)status);
}
#endif
#ifdef EXAMPLE_CUSTOM
static void update_count(void *label, const pxa_apps_event_t *event) {
    if (event && event->type != PXA_APPS_CATALOG) return;
    size_t count, total;
    pxa_status_t status = pxa_apps_query(0, NULL, 0, &count, &total);
    if (status == PXA_STATUS_OK) lv_label_set_text_fmt(label, "%u apps", (unsigned)total);
    else lv_label_set_text(label, status == PXA_STATUS_WOULD_BLOCK ? "Scanning..." : "Unavailable");
}
#endif

static bool start_pxa(void) {
    if (!start_display(NULL)) return false;
    const esp_vfs_littlefs_conf_t fs = {.base_path = CONFIG_PXA_MOUNT_POINT,
        .partition_label = CONFIG_PXA_STORAGE_PARTITION_LABEL, .format_if_mount_failed = false};
    if (esp_vfs_littlefs_register(&fs) != ESP_OK ||
        pxa_embed_register_littlefs() != PXA_STATUS_OK) return false;
    const pxa_port_t port = {.struct_size = sizeof(port), .width = WIDTH, .height = HEIGHT};
    pxa_embed_config_t config = PXA_EMBED_CONFIG_INIT();
    config.port = &port;
#ifdef EXAMPLE_EMBED
    config.select_file = select_file;
#endif
    if (pxa_embed_start(&config) != PXA_STATUS_OK) return false;
    lv_lock();
#ifdef EXAMPLE_CUSTOM
    lv_obj_t *label = lv_label_create(lv_screen_active());
    static uint32_t token;
    bool ok = pxa_apps_subscribe(update_count, label, &token) == PXA_STATUS_OK;
    if (ok) update_count(label, NULL);
#else
    bool ok = pxa_embed_manager_mount(lv_screen_active()) == PXA_STATUS_OK;
#endif
    lv_unlock();
    return ok;
}
#endif

void app_main(void) {
    if (nvs_flash_init() != ESP_OK || pxa_esp_security_initialize_early() != PXA_STATUS_OK ||
        !start_pxa()) {
        ESP_LOGE("example", "Startup failed. Check the pre-provisioned storage and display.");
        return;
    }
    for (;;) {
        uint32_t wait = lv_timer_handler();
        vTaskDelay(pdMS_TO_TICKS(LV_CLAMP(1, wait, 20)));
    }
}

/* SPDX-License-Identifier: Apache-2.0 */
#include <assert.h>
#include <lvgl.h>
#define ESP_PLATFORM 1
#include "../src/ui/pxa_esp_standalone.c"

static uint32_t tile = 0xdae7ffff, ink = 0x355a9fff;
static const uint32_t pixels[] = {0xffc08040};
static const lv_image_dsc_t artwork = {
    .header = {.magic = LV_IMAGE_HEADER_MAGIC, .cf = LV_COLOR_FORMAT_ARGB8888,
               .w = 1, .h = 1, .stride = 4},
    .data = (const uint8_t *)pixels, .data_size = sizeof(pixels)
};
static unsigned releases;
static bool opaque;

uint32_t pxa_esp_host_ui_color(uint8_t index) {
    if (index == PXA_UI_THEME_PRIMARY_CONTAINER) return tile;
    if (index == PXA_UI_THEME_PRIMARY) return ink;
    return 0x121212ff;
}

void pxa_esp_system_overlay_set_fullscreen_opaque(bool value) { opaque = value; }

bool pxa_esp_package_store_icon_source(const char *identity,
    pxa_esp_package_icon_variant_t variant, pxa_esp_package_icon_source_t *source) {
    assert(variant == PXA_ESP_PACKAGE_ICON_INSTALLED);
    if (strcmp(identity, "missing") == 0) return false;
    snprintf(source->relative_path, sizeof(source->relative_path), "%s", identity);
    return true;
}

static void release_icon(void *context) { (void)context; ++releases; }

pxa_host_icon_t pxa_esp_package_icon_load(const char *root, const char *path) {
    (void)root;
    if (strcmp(path, "custom") == 0)
        return (pxa_host_icon_t){&artwork, release_icon, NULL};
    return (pxa_host_icon_t){0};
}

static lv_obj_t *launch(const char *id) {
    pxa_esp_ui_shell_post_app_launch(id);
    (void)lv_timer_handler();
    assert(opaque && lv_obj_get_child_count(g_launch_overlay) == 1);
    return lv_obj_get_child(g_launch_overlay, 0);
}

static void check_fallback(const char *id, int32_t size) {
    lv_obj_t *actual = launch(id);
    lv_obj_t *expected = pxa_lvgl_default_app_icon_create(lv_screen_active(), size,
        lv_color_hex(tile >> 8), lv_color_hex(ink >> 8));
    lv_draw_buf_t *desktop = lv_snapshot_take(expected, LV_COLOR_FORMAT_ARGB8888);
    lv_draw_buf_t *cover = lv_snapshot_take(actual, LV_COLOR_FORMAT_ARGB8888);
    assert(desktop && cover && cover->header.w == (uint32_t)size && cover->header.h == (uint32_t)size);
    for (int32_t y = 0; y < size; ++y)
        assert(!memcmp(lv_draw_buf_goto_xy(desktop, 0, y), lv_draw_buf_goto_xy(cover, 0, y),
                       (size_t)size * 4));
    /* The original artwork has a solid window, a cutout dot and caption,
     * and a two-tone content block. Check the same landmarks in both palettes. */
    const uint8_t *surface = lv_draw_buf_goto_xy(cover, size / 2, size / 8);
    const uint8_t *window = lv_draw_buf_goto_xy(cover, size / 2, size * 3 / 4);
    const uint8_t *content = lv_draw_buf_goto_xy(cover, size / 2, size / 2);
    assert(memcmp(window, surface, 4));
    assert(memcmp(content, window, 4) && memcmp(content, surface, 4));
    assert(!memcmp(surface, lv_draw_buf_goto_xy(cover, size * 3 / 8, size * 3 / 10), 4));
    assert(!memcmp(surface, lv_draw_buf_goto_xy(cover, size * 2 / 5, size * 68 / 100), 4));
    lv_draw_buf_destroy(cover);
    lv_draw_buf_destroy(desktop);
    lv_obj_delete(expected);
    pxa_host_interrupt_launch_animation();
    assert(!opaque);
}

static void flush(lv_display_t *display, const lv_area_t *area, uint8_t *data) {
    (void)area; (void)data; lv_display_flush_ready(display);
}

int main(void) {
    static uint32_t buffer[480 * 24];
    lv_init();
    lv_display_t *display = lv_display_create(320, 240);
    lv_display_set_buffers(display, buffer, NULL, sizeof(buffer), LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_flush_cb(display, flush);
    check_fallback("missing", 48);
    tile = 0x293f68ff;
    ink = 0xadc8ffff;
    lv_display_set_resolution(display, 480, 854);
    check_fallback("unreadable", 80);
    lv_obj_t *custom = launch("custom");
    assert(lv_obj_has_class(custom, &lv_image_class) && lv_image_get_src(custom) == &artwork);
    pxa_host_interrupt_launch_animation();
    assert(releases == 1 && !opaque);
    lv_deinit();
    puts("Launch icon: missing and unreadable artwork match the system tile; custom artwork retained");
}

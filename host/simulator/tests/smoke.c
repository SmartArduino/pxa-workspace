// SPDX-License-Identifier: MIT
#include <stdio.h>
#include <string.h>
#include "pxa_package_catalog.h"

bool fixture_callbacks_ready(void);

/* A public P-256 SPKI, used only to initialize the empty test store. */
static const uint8_t fixture_publisher[] = {
    0x30, 0x59, 0x30, 0x13, 0x06, 0x07, 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x02,
    0x01, 0x06, 0x08, 0x2a, 0x86, 0x48, 0xce, 0x3d, 0x03, 0x01, 0x07, 0x03,
    0x42, 0x00, 0x04, 0x4d, 0x1e, 0x5d, 0xe3, 0xf6, 0xbf, 0x90, 0xa1, 0xb9,
    0x7f, 0x60, 0xab, 0xee, 0x6e, 0x4f, 0xaf, 0xec, 0x89, 0xd1, 0x3b, 0x5f,
    0x02, 0xd0, 0x45, 0xe6, 0xfa, 0xbd, 0xd6, 0x6e, 0x9c, 0xb3, 0xea, 0xef,
    0xfe, 0x12, 0x0a, 0x0a, 0xef, 0x53, 0x16, 0x91, 0x26, 0x1c, 0x6b, 0x27,
    0x3a, 0x91, 0x36, 0x7d, 0xdb, 0xba, 0x2c, 0x5a, 0x93, 0xb5, 0x1f, 0x6b,
    0xec, 0x27, 0xbc, 0xd0, 0x1e, 0xfb, 0x93,
};

static void flush(lv_display_t *display, const lv_area_t *area, uint8_t *pixels)
{
    (void)area;
    (void)pixels;
    lv_display_flush_ready(display);
}

static bool smoke_signed_app(const char *app_id, const char *locale, uint8_t direction)
{
    simulator_pxa_system_app_t app;
    if (!simulator_pxa_set_locale(locale, direction) ||
        simulator_pxa_system_list(&app, 1) != 1 || strcmp(app.app_id, app_id) != 0 ||
        !simulator_pxa_start(app_id) || !simulator_pxa_is_active()) {
        fprintf(stderr, "Signed Guest did not start for locale %s\n", locale);
        return false;
    }
    lv_tick_inc(20);
    (void)lv_timer_handler();
    if (simulator_pxa_dispatch_back() != 0) {
        fprintf(stderr, "Signed Guest did not leave Back to the Host\n");
        return false;
    }
    simulator_pxa_stop();
    return !simulator_pxa_is_active();
}

int main(int argc, char **argv)
{
    const bool signed_app = argc == 3 && strcmp(argv[1], "--signed-app") == 0;
    if (!signed_app) {
        if (argc != 2) return 2;
        FILE *key = fopen(argv[1], "wb");
        if (!key) return 2;
        const bool key_written = fwrite(fixture_publisher, 1, sizeof(fixture_publisher), key) ==
                                 sizeof(fixture_publisher);
        if (fclose(key) != 0 || !key_written) return 2;
    }

    lv_init();
    static uint32_t line[296 * 8];
    lv_display_t *display = lv_display_create(296, 240);
    if (!display) return 2;
    lv_display_set_buffers(display, line, NULL, sizeof(line), LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_flush_cb(display, flush);
    simulator_pxa_set_display_metrics(296, 240, NULL);

    bool passed = true;
    for (unsigned iteration = 0; iteration < 2; ++iteration) {
        if (!simulator_pxa_initialize()) {
            fprintf(stderr, "Simulator host initialization failed\n");
            passed = false;
        } else if (signed_app) {
            const char *locale = iteration == 0 ? "en-US" :
                "ar-x-abcdefgh-abcdefgh-abcdefgh-abcdefgh-abcdefgh-abcdefgh-abcd";
            passed = smoke_signed_app(argv[2], locale, (uint8_t)iteration);
        } else {
            lv_tick_inc(20);
            (void)lv_timer_handler();
            passed = fixture_callbacks_ready() &&
                     !simulator_pxa_system_list(NULL, 0) &&
                     !simulator_pxa_is_active() &&
                     simulator_pxa_dispatch_back() == 0 &&
                     simulator_pxa_game_render_self_test() &&
                     simulator_pxa_provider_self_test();
            if (!passed) fprintf(stderr, "Simulator host catalog, Back, renderer or provider smoke failed\n");
        }
        simulator_pxa_shutdown();
        if (!passed) break;
    }

    lv_deinit();
    if (passed) puts("Simulator host integration smoke passed");
    return passed ? 0 : 1;
}

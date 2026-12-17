// SPDX-License-Identifier: Apache-2.0
#include "display.h"
#include "doit_gamekit_2_panel.h"
#include <driver/gpio.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <lvgl.h>

namespace {
constexpr const char* kTag = "gamekit-lcd";
constexpr auto kLandscape = doit_gamekit_2::LandscapeRotation::Deg270;
constexpr size_t kBufferBytes = GAMEKIT_WIDTH * 16 * sizeof(uint16_t);
static_assert(GAMEKIT_WIDTH == doit_gamekit_2::kWidth && GAMEKIT_HEIGHT == doit_gamekit_2::kHeight);
DoitGamekit2Panel panel;
uint16_t* native_pixels;
uint32_t flushes, failed;
bool backlight_on, frame_failed;

uint32_t tick_ms() { return static_cast<uint32_t>(esp_timer_get_time() / 1000); }

void flush(lv_display_t* display, const lv_area_t* area, uint8_t* pixels) {
    using namespace doit_gamekit_2;
    const int width = lv_area_get_width(area);
    const int height = lv_area_get_height(area);
    const auto stride = lv_display_get_buf_active(display)->header.stride / sizeof(uint16_t);
    RotateRgb565Patch<kWireOrder>(reinterpret_cast<const uint16_t*>(pixels), stride, native_pixels,
        GAMEKIT_WIDTH, GAMEKIT_HEIGHT, area->x1, area->y1, width, height, kLandscape);
    const auto window = RotateWindow(area->x1, area->y1, area->x2, area->y2, kLandscape);
    const esp_err_t status = panel.Draw(native_pixels, window);
    if (status == ESP_OK) {
        ++flushes;
    } else {
        frame_failed = true;
        if (++failed == 1) ESP_LOGE(kTag, "ST7789V flush failed: %s", esp_err_to_name(status));
    }
    if (lv_display_flush_is_last(display)) {
        if (!backlight_on && !frame_failed) {
            backlight_on = gpio_set_level(static_cast<gpio_num_t>(kLcdBacklight), 1) == ESP_OK;
            ESP_LOGI(kTag, "native portrait flush ready, logical=320x240 native=240x320 RGB565, backlight=%d",
                     backlight_on);
        }
        frame_failed = false;
    }
    lv_display_flush_ready(display);
}
}

bool gamekit_display_start() {
    using namespace doit_gamekit_2;
    const auto backlight = static_cast<gpio_num_t>(kLcdBacklight);
    if (gpio_reset_pin(backlight) != ESP_OK || gpio_set_pull_mode(backlight, GPIO_PULLDOWN_ONLY) != ESP_OK ||
        gpio_set_level(backlight, 0) != ESP_OK || gpio_set_direction(backlight, GPIO_MODE_OUTPUT) != ESP_OK ||
        !panel.Initialize() ||
        panel.DisplayOn() != ESP_OK) return false;

    native_pixels = static_cast<uint16_t*>(heap_caps_aligned_alloc(64,
        kNativeWidth * kNativeHeight * sizeof(uint16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    void* draw_buffer = heap_caps_aligned_alloc(64, kBufferBytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!native_pixels || !draw_buffer) return false;
    lv_init();
    lv_tick_set_cb(tick_ms);
    lv_display_t* display = lv_display_create(GAMEKIT_WIDTH, GAMEKIT_HEIGHT);
    if (!display) return false;
    lv_display_set_dpi(display, 125);
    lv_display_set_color_format(display, LV_COLOR_FORMAT_RGB565);
    lv_display_set_buffers(display, draw_buffer, nullptr, kBufferBytes, LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_flush_cb(display, flush);
    return lv_display_get_buf_active(display) != nullptr;
}

void gamekit_display_status() {
    ESP_LOGI(kTag, "flushes=%lu errors=%lu backlight=%d", static_cast<unsigned long>(flushes),
             static_cast<unsigned long>(failed), backlight_on);
}

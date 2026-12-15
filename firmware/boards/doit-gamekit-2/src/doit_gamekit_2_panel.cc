#include "doit_gamekit_2_panel.h"
#include "doit_gamekit_2_config.h"
#include <algorithm>
#include <cstring>
#include <driver/gpio.h>
#include <esp_heap_caps.h>
#include <esp_lcd_panel_commands.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <sdkconfig.h>

namespace {
// game_-console/components/lcd/st7789.c, CL32CK223-18A ST7789V TN sequence.
struct Command { uint8_t command, count, bytes[14]; };
constexpr Command kInitialization[] = {
    {0x3a, 1, {0x05}},
    {0xb0, 2, {0x00, 0xf8}}, // RAMCTRL, little-endian RGB565 in native portrait scan order.
    {0xb2, 5, {0x0c, 0x0c, 0x00, 0x33, 0x33}},
    {0xb7, 1, {0x35}}, {0xbb, 1, {0x28}}, {0xc0, 1, {0x2c}},
    {0xc2, 1, {0x01}}, {0xc3, 1, {0x0b}}, {0xc4, 1, {0x20}},
    {0xc6, 1, {0x0f}}, {0xd0, 2, {0xa4, 0xa1}},
    {0xe0, 14, {0xd0, 0x01, 0x08, 0x0f, 0x11, 0x2a, 0x36,
                0x55, 0x44, 0x3a, 0x0b, 0x06, 0x11, 0x20}},
    {0xe1, 14, {0xd0, 0x02, 0x07, 0x0a, 0x0b, 0x18, 0x34,
                0x43, 0x4a, 0x2b, 0x1b, 0x1c, 0x22, 0x1f}},
};
constexpr size_t kFramePixels = doit_gamekit_2::kNativeWidth * doit_gamekit_2::kNativeHeight;
constexpr size_t kPatchPixels = 3 * kFramePixels / 4;
}

bool DoitGamekit2Panel::Initialize(esp_lcd_panel_io_handle_t io, size_t max_color_bytes) {
    using namespace doit_gamekit_2;
    io_ = io;
    max_color_pixels_ = max_color_bytes / sizeof(uint16_t);
    if (!io_ || !max_color_pixels_) return false;
    const gpio_config_t reset = {
        .pin_bit_mask = 1ULL << kLcdReset, .mode = GPIO_MODE_OUTPUT,
    };
    if (gpio_config(&reset) != ESP_OK) return false;
    gpio_set_level(gpio_num_t(kLcdReset), 1);
    vTaskDelay(pdMS_TO_TICKS(20));
    gpio_set_level(gpio_num_t(kLcdReset), 0);
    vTaskDelay(pdMS_TO_TICKS(20));
    gpio_set_level(gpio_num_t(kLcdReset), 1);
    vTaskDelay(pdMS_TO_TICKS(120));
    if (esp_lcd_panel_io_tx_param(io_, 0x01, nullptr, 0) != ESP_OK) return false;
    vTaskDelay(pdMS_TO_TICKS(150));
    if (esp_lcd_panel_io_tx_param(io_, 0x11, nullptr, 0) != ESP_OK) return false;
    vTaskDelay(pdMS_TO_TICKS(120));
    // Keep memory writes in the panel's native scan order. Hardware MV turns
    // a frame boundary into a diagonal seam; orientation belongs to the copier.
    uint8_t madctl = 0;
#if CONFIG_PXA_DOIT2_LCD_BGR
    madctl |= 0x08;
#endif
    for (const auto& command : kInitialization) {
        if (esp_lcd_panel_io_tx_param(io_, command.command, command.bytes, command.count) != ESP_OK)
            return false;
        // Preserve reference command ordering, gamma, voltage and pixel format.
        if (command.command == 0x3a && esp_lcd_panel_io_tx_param(io_, 0x36, &madctl, 1) != ESP_OK)
            return false;
    }
#if CONFIG_PXA_DOIT2_LCD_INVERT
    constexpr int inversion = 0x21;
#else
    constexpr int inversion = 0x20;
#endif
    if (esp_lcd_panel_io_tx_param(io_, inversion, nullptr, 0) != ESP_OK ||
        esp_lcd_panel_io_tx_param(io_, 0x13, nullptr, 0) != ESP_OK) return false;
    if (SetWindow({}) != ESP_OK) return false;
    patch_ = static_cast<uint16_t*>(heap_caps_aligned_alloc(
        64, kPatchPixels * sizeof(uint16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    vTaskDelay(pdMS_TO_TICKS(10));
    ESP_LOGI("gamekit1_panel", "ST7789V TN reference init: COLMOD=0x05 MADCTL=0x%02x, inversion=%s",
             madctl, inversion == 0x20 ? "off" : "on");
    return true;
}

esp_err_t DoitGamekit2Panel::DisplayOn() {
    const auto error = esp_lcd_panel_io_tx_param(io_, 0x29, nullptr, 0);
    vTaskDelay(pdMS_TO_TICKS(100));
    return error;
}

esp_err_t DoitGamekit2Panel::SetWindow(doit_gamekit_2::NativeWindow window) {
    if (window_valid_ && window == active_window_) return ESP_OK;
    window_valid_ = false;
    const int x = CONFIG_PXA_DOIT2_LCD_X_GAP + window.x;
    const int y = CONFIG_PXA_DOIT2_LCD_Y_GAP + window.y;
    const int right = x + window.width - 1, bottom = y + window.height - 1;
    const uint8_t columns[] = {uint8_t(x >> 8), uint8_t(x), uint8_t(right >> 8), uint8_t(right)};
    const uint8_t rows[] = {uint8_t(y >> 8), uint8_t(y), uint8_t(bottom >> 8), uint8_t(bottom)};
    const auto column_result = esp_lcd_panel_io_tx_param(io_, LCD_CMD_CASET, columns, sizeof(columns));
    if (column_result != ESP_OK) return column_result;
    const auto row_result = esp_lcd_panel_io_tx_param(io_, LCD_CMD_RASET, rows, sizeof(rows));
    if (row_result == ESP_OK) {
        active_window_ = window;
        window_valid_ = true;
    }
    return row_result;
}

esp_err_t DoitGamekit2Panel::Draw(const uint16_t* native, doit_gamekit_2::NativeWindow window) {
    using namespace doit_gamekit_2;
    if (!native || !max_color_pixels_) return ESP_ERR_INVALID_ARG;
    size_t pixels = size_t(window.width) * window.height;
    if (patch_ && pixels <= kPatchPixels) {
        const auto* row = native + window.y * kNativeWidth + window.x;
        for (int y = 0; y < window.height; ++y)
            std::memcpy(patch_ + y * window.width, row + y * kNativeWidth,
                        window.width * sizeof(uint16_t));
        native = patch_;
    } else {
        window = {};
        pixels = kFramePixels;
    }
    const auto window_result = SetWindow(window);
    if (window_result != ESP_OK) return window_result;
    // RAMWR restarts at the window's origin. The DMA source stays valid until
    // the submit worker drains the queue, including on a partial failure.
    for (size_t offset = 0; offset < pixels;) {
        const size_t count = std::min(max_color_pixels_, pixels - offset);
        const int command = offset == 0 ? LCD_CMD_RAMWR : LCD_CMD_RAMWRC;
        const auto error = esp_lcd_panel_io_tx_color(io_, command, native + offset,
                                                     count * sizeof(uint16_t));
        if (error != ESP_OK) return error;
        offset += count;
    }
    return ESP_OK;
}

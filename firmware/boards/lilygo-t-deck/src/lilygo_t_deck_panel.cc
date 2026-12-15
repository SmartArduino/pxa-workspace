// SPDX-License-Identifier: MIT
#include "lilygo_t_deck_panel.h"
#include "lilygo_t_deck_config.h"
#include <algorithm>
#include <cstring>
#include <esp_heap_caps.h>
#include <esp_lcd_panel_commands.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <sdkconfig.h>

// Kconfig omits disabled boolean symbols from sdkconfig.h.
#ifndef CONFIG_PXA_TDECK_LCD_INVERT
#define CONFIG_PXA_TDECK_LCD_INVERT 0
#endif
#ifndef CONFIG_PXA_TDECK_LCD_BGR
#define CONFIG_PXA_TDECK_LCD_BGR 0
#endif

namespace {
constexpr char kTag[] = "tdeck_panel";
// Register values published in the vendor's ST7789 setup for this 2.8 inch IPS
// module. RAMCTRL additionally selects little-endian RGB565 so frames need no
// byte swap; LCMCTRL 0x2c keeps the documented colour order with MADCTL.BGR=0.
struct Command { uint8_t command, count, bytes[14]; };
constexpr Command kInitialization[] = {
    {0x3a, 1, {0x55}},
    {0xb0, 2, {0x00, 0xf8}},
    {0xb2, 5, {0x0c, 0x0c, 0x00, 0x33, 0x33}},
    {0xb7, 1, {0x75}}, {0xbb, 1, {0x1a}}, {0xc0, 1, {0x2c}},
    {0xc2, 1, {0x01}}, {0xc3, 1, {0x13}}, {0xc4, 1, {0x20}},
    {0xc6, 1, {0x0f}}, {0xd0, 2, {0xa4, 0xa1}},
    {0xe0, 14, {0xd0, 0x0d, 0x14, 0x0d, 0x0d, 0x09, 0x38,
                0x44, 0x4e, 0x3a, 0x17, 0x18, 0x2f, 0x30}},
    {0xe1, 14, {0xd0, 0x09, 0x0f, 0x08, 0x07, 0x14, 0x37,
                0x44, 0x4d, 0x38, 0x15, 0x16, 0x2c, 0x3e}},
};
constexpr size_t kFramePixels = lilygo_t_deck::kNativeWidth * lilygo_t_deck::kNativeHeight;
constexpr size_t kPatchPixels = 3 * kFramePixels / 4;
}

bool LilygoTDeckPanel::Initialize(esp_lcd_panel_io_handle_t io, size_t max_color_bytes) {
    io_ = io;
    max_color_pixels_ = max_color_bytes / sizeof(uint16_t);
    if (!io_ || !max_color_pixels_) return false;
    // The module has no reset line and keeps its registers across an ESP32
    // reset, so always start from a software reset and the complete sequence.
    if (esp_lcd_panel_io_tx_param(io_, LCD_CMD_SWRESET, nullptr, 0) != ESP_OK) return false;
    vTaskDelay(pdMS_TO_TICKS(150));
    if (esp_lcd_panel_io_tx_param(io_, LCD_CMD_SLPOUT, nullptr, 0) != ESP_OK) return false;
    vTaskDelay(pdMS_TO_TICKS(120));
    // Keep memory writes in the panel's native scan order. Hardware MV turns
    // a frame boundary into a diagonal seam; orientation belongs to the copier.
    uint8_t madctl = 0;
#if CONFIG_PXA_TDECK_LCD_BGR
    madctl |= 0x08;
#endif
    for (const auto& command : kInitialization) {
        if (esp_lcd_panel_io_tx_param(io_, command.command, command.bytes, command.count) != ESP_OK)
            return false;
        if (command.command == 0x3a && esp_lcd_panel_io_tx_param(io_, LCD_CMD_MADCTL, &madctl, 1) != ESP_OK)
            return false;
    }
#if CONFIG_PXA_TDECK_LCD_GAMMA_CURVE
    // Optional GAMSET for panels that look washed out with the default curve.
    const uint8_t gamma = CONFIG_PXA_TDECK_LCD_GAMMA_CURVE;
    if (esp_lcd_panel_io_tx_param(io_, LCD_CMD_GAMSET, &gamma, 1) != ESP_OK) return false;
#endif
#if CONFIG_PXA_TDECK_LCD_INVERT
    constexpr int inversion = LCD_CMD_INVON;
#else
    constexpr int inversion = LCD_CMD_INVOFF;
#endif
    if (esp_lcd_panel_io_tx_param(io_, inversion, nullptr, 0) != ESP_OK ||
        esp_lcd_panel_io_tx_param(io_, LCD_CMD_NORON, nullptr, 0) != ESP_OK) return false;
    if (SetWindow({}) != ESP_OK) return false;
    patch_ = static_cast<uint16_t*>(heap_caps_aligned_alloc(
        64, kPatchPixels * sizeof(uint16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    vTaskDelay(pdMS_TO_TICKS(10));
    ESP_LOGI(kTag, "ST7789 IPS init: COLMOD=0x55 MADCTL=0x%02x, inversion=%s",
             madctl, inversion == LCD_CMD_INVOFF ? "off" : "on");
    return true;
}

esp_err_t LilygoTDeckPanel::DisplayOn() {
    const auto error = esp_lcd_panel_io_tx_param(io_, LCD_CMD_DISPON, nullptr, 0);
    vTaskDelay(pdMS_TO_TICKS(100));
    return error;
}

esp_err_t LilygoTDeckPanel::SetWindow(lilygo_t_deck::NativeWindow window) {
    if (window_valid_ && window == active_window_) return ESP_OK;
    window_valid_ = false;
    const int x = CONFIG_PXA_TDECK_LCD_X_GAP + window.x;
    const int y = CONFIG_PXA_TDECK_LCD_Y_GAP + window.y;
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

esp_err_t LilygoTDeckPanel::Draw(const uint16_t* native, lilygo_t_deck::NativeWindow window) {
    using namespace lilygo_t_deck;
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

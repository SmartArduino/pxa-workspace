#pragma once
// SPDX-License-Identifier: MIT
#include <cstddef>
#include <cstdint>
#include <esp_lcd_panel_io.h>
#include "lilygo_t_deck_rotation.h"

class LilygoTDeckPanel {
public:
    bool Initialize(esp_lcd_panel_io_handle_t io, size_t max_color_bytes);
    esp_err_t DisplayOn();
    esp_err_t Draw(const uint16_t* native, lilygo_t_deck::NativeWindow window);
private:
    esp_err_t SetWindow(lilygo_t_deck::NativeWindow window);
    esp_lcd_panel_io_handle_t io_ = nullptr;
    size_t max_color_pixels_ = 0;
    lilygo_t_deck::NativeWindow active_window_{};
    bool window_valid_ = false;
    uint16_t* patch_ = nullptr;
};

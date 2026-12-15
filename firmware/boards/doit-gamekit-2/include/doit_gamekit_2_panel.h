#pragma once
#include <cstddef>
#include <cstdint>
#include <esp_lcd_panel_io.h>
#include "doit_gamekit_2_rotation.h"

class DoitGamekit2Panel {
public:
    bool Initialize(esp_lcd_panel_io_handle_t io, size_t max_color_bytes);
    esp_err_t DisplayOn();
    esp_err_t Draw(const uint16_t* native, doit_gamekit_2::NativeWindow window);
private:
    esp_err_t SetWindow(doit_gamekit_2::NativeWindow window);
    esp_lcd_panel_io_handle_t io_ = nullptr;
    size_t max_color_pixels_ = 0;
    doit_gamekit_2::NativeWindow active_window_{};
    bool window_valid_ = false;
    uint16_t* patch_ = nullptr;
};

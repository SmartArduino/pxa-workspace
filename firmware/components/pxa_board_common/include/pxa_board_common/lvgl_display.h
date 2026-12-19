#pragma once

// Optional adapter for RGB565 panels already initialized by the board.
// Include only from boards that depend on esp_lcd and esp_lvgl_port.
#include <esp_lvgl_port.h>
#include <soc/soc_caps.h>

namespace pxa_board_common {

enum class LcdBus { Spi, Rgb, Dsi };

struct Panel {
    esp_lcd_panel_handle_t handle = nullptr;
    esp_lcd_panel_io_handle_t io = nullptr;       // Required for SPI.
    esp_lcd_panel_handle_t control = nullptr;     // Optional separate control panel.
    lvgl_port_rotation_cfg_t orientation = {};
    bool swap_bytes = false;
    bool bounce_buffer = false;                  // RGB panel has bounce buffers.
};

struct DrawBuffers {
    uint32_t width;
    uint32_t height;
    uint32_t lines;
    uint32_t count;

    constexpr bool valid() const {
        return width && height && lines && lines <= height && (count == 1 || count == 2)
            && width <= UINT32_MAX / sizeof(uint16_t) / count / lines;
    }
    constexpr uint32_t transfer_bytes() const {
        return valid() ? width * lines * sizeof(uint16_t) : 0;
    }
};

// The caller owns LVGL startup. The port owns flush completion and allocates
// the partial draw buffers once. No wrapper runs on the per-frame path.
template<LcdBus Bus>
lv_display_t* AddDisplay(const Panel& panel, const DrawBuffers& buffers) {
    if (!panel.handle || !buffers.valid() || (Bus == LcdBus::Spi && !panel.io))
        return nullptr;
    lvgl_port_display_cfg_t config = {};
    config.panel_handle = panel.handle;
    config.io_handle = panel.io;
    config.control_handle = panel.control;
    config.hres = buffers.width;
    config.vres = buffers.height;
    config.buffer_size = buffers.width * buffers.lines;
    config.double_buffer = buffers.count == 2;
    config.color_format = LV_COLOR_FORMAT_RGB565;
    config.rotation = panel.orientation;
    config.flags.buff_dma = true;
    config.flags.swap_bytes = panel.swap_bytes;
    if constexpr (Bus == LcdBus::Spi) {
        return lvgl_port_add_disp(&config);
    } else if constexpr (Bus == LcdBus::Rgb) {
#if SOC_LCDCAM_RGB_LCD_SUPPORTED
        lvgl_port_display_rgb_cfg_t rgb = {};
        rgb.flags.bb_mode = panel.bounce_buffer;
        return lvgl_port_add_disp_rgb(&config, &rgb);
#else
        static_assert(Bus != LcdBus::Rgb, "This target lacks RGB panel support");
#endif
    } else {
#if SOC_MIPI_DSI_SUPPORTED
        const lvgl_port_display_dsi_cfg_t dsi = {};
        return lvgl_port_add_disp_dsi(&config, &dsi);
#else
        static_assert(Bus != LcdBus::Dsi, "This target lacks MIPI-DSI support");
#endif
    }
}

// Bind a board-owned touch controller without starting a second input task.
#ifdef ESP_LVGL_PORT_TOUCH_COMPONENT
inline lv_indev_t* AddTouch(lv_display_t* display, esp_lcd_touch_handle_t touch) {
    if (!display || !touch) return nullptr;
    lvgl_port_touch_cfg_t config = {};
    config.disp = display;
    config.handle = touch;
    config.scale.x = config.scale.y = 1.0f;
    return lvgl_port_add_touch(&config);
}
#endif

}  // namespace pxa_board_common

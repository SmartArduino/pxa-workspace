#pragma once

#include <climits>
#include <driver/spi_master.h>
#include <esp_lcd_io_spi.h>
#include <esp_lcd_panel_st7789.h>
#include <pxa_board_common/lvgl_display.h>

namespace pxa_board_common {

// Optional starter for a dedicated write-only bus, standard 8-bit commands,
// active-low reset and no panel-specific vendor command sequence.
// Power supplies and backlight remain under board control.
struct St7789 {
    spi_host_device_t host;
    int mosi, clock, cs, dc, reset;
    unsigned clock_hz;
    int mode;
    lcd_rgb_element_order_t color_order;
    bool invert;
    bool swap_bytes;
};

inline esp_err_t StartSt7789(const St7789& lcd, uint32_t transfer_bytes,
                            Panel& panel) {
    if (panel.io || panel.handle || !transfer_bytes || transfer_bytes > INT_MAX ||
        !lcd.clock_hz || lcd.mode < 0 || lcd.mode > 3) return ESP_ERR_INVALID_ARG;
    spi_bus_config_t bus = {};
    bus.mosi_io_num = lcd.mosi;
    bus.miso_io_num = bus.quadwp_io_num = bus.quadhd_io_num = -1;
    bus.sclk_io_num = lcd.clock;
    bus.max_transfer_sz = int(transfer_bytes);
    esp_err_t result = spi_bus_initialize(lcd.host, &bus, SPI_DMA_CH_AUTO);
    if (result != ESP_OK) return result;

    esp_lcd_panel_io_spi_config_t io = {};
    io.cs_gpio_num = gpio_num_t(lcd.cs);
    io.dc_gpio_num = gpio_num_t(lcd.dc);
    io.spi_mode = lcd.mode;
    io.pclk_hz = lcd.clock_hz;
    io.trans_queue_depth = 4;
    io.lcd_cmd_bits = io.lcd_param_bits = 8;
    esp_lcd_panel_dev_config_t device = {};
    device.reset_gpio_num = gpio_num_t(lcd.reset);
    device.rgb_ele_order = lcd.color_order;
    device.bits_per_pixel = 16;
    result = esp_lcd_new_panel_io_spi(lcd.host, &io, &panel.io);
    if (result == ESP_OK) result = esp_lcd_new_panel_st7789(panel.io, &device, &panel.handle);
    if (result == ESP_OK) result = esp_lcd_panel_reset(panel.handle);
    if (result == ESP_OK) result = esp_lcd_panel_init(panel.handle);
    if (result == ESP_OK) result = esp_lcd_panel_invert_color(panel.handle, lcd.invert);
    if (result == ESP_OK) result = esp_lcd_panel_disp_on_off(panel.handle, true);
    if (result != ESP_OK) {
        if (panel.handle) esp_lcd_panel_del(panel.handle);
        if (panel.io) esp_lcd_panel_io_del(panel.io);
        spi_bus_free(lcd.host);
        panel.handle = nullptr;
        panel.io = nullptr;
        return result;
    }
    panel.swap_bytes = lcd.swap_bytes;
    return ESP_OK;
}

}  // namespace pxa_board_common

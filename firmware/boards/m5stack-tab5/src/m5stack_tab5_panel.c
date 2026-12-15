// SPDX-FileCopyrightText: 2026 SmartArduino
// SPDX-License-Identifier: Apache-2.0
// Timings follow espressif/esp-bsp bsp/m5stack_tab5. The vendor command
// tables are its unmodified files: see vendor/esp-bsp/NOTICE.
#include "m5stack_tab5_panel.h"
#include <esp_check.h>
#include <esp_lcd_mipi_dsi.h>
#include <esp_ldo_regulator.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <sdkconfig.h>

// Field layout of the esp_lcd vendor drivers' init command structures.
typedef struct {
    int cmd;
    const void *data;
    size_t data_bytes;
    unsigned int delay_ms;
} tab5_lcd_init_cmd_t;
#define ili9881c_lcd_init_cmd_t tab5_lcd_init_cmd_t
#define st7123_lcd_init_cmd_t tab5_lcd_init_cmd_t
#include "vendor/esp-bsp/disp_init_data.h"
#include "vendor/esp-bsp/disp_init_data_1.h"
#include "vendor/esp-bsp/disp_init_data_st7121.h"

#define TAB5_COUNT(table) (sizeof(table) / sizeof((table)[0]))

// The commands Espressif's esp_lcd_ili9881c driver issues itself ahead of
// the vendor table: two data lanes on page 1, then on page 0 sleep out,
// RGB element order and 16-bit pixels. The ST712x tables are complete.
static const tab5_lcd_init_cmd_t ili9881c_prefix[] = {
    {0xFF, (uint8_t[]){0x98, 0x81, 0x01}, 3, 0},
    {0xB7, (uint8_t[]){0x03}, 1, 0},
    {0xFF, (uint8_t[]){0x98, 0x81, 0x00}, 3, 0},
    {0x11, NULL, 0, 120},
    {0x36, (uint8_t[]){0x00}, 1, 0},
    {0x3A, (uint8_t[]){0x55}, 1, 0},
};

typedef struct {
    m5stack_tab5_panel_profile_t profile;
    const tab5_lcd_init_cmd_t *prefix;
    size_t prefix_count;
    const tab5_lcd_init_cmd_t *init;
    size_t init_count;
    esp_lcd_dpi_panel_config_t dpi;
} panel_config_t;

// The default DPI clock source is 240 MHz with an integer divider, so the
// 70 MHz the reference projects request for the ST712x panels is produced
// as 80 MHz. Ask for the frequencies the divider can actually make.
static const panel_config_t ili9881c = {
    .profile = {
        .name = "ILI9881C", .capture_source = "ili9881c-dsi-completed",
        .width = 720, .height = 1280, .density_dpi = CONFIG_PXA_TAB5_DENSITY_DPI,
        .lane_mbps = 1000, .gt911_touch = true,
    },
    .prefix = ili9881c_prefix, .prefix_count = TAB5_COUNT(ili9881c_prefix),
    .init = disp_init_data_ili9881c, .init_count = TAB5_COUNT(disp_init_data_ili9881c),
    .dpi = {
        .dpi_clock_freq_mhz = 60.0f, .out_color_format = LCD_COLOR_FMT_RGB565,
        .video_timing = {
            .hsync_pulse_width = 40, .hsync_back_porch = 140, .hsync_front_porch = 40,
            .vsync_pulse_width = 4, .vsync_back_porch = 20, .vsync_front_porch = 20,
        },
    },
};

static const panel_config_t st7123 = {
    .profile = {
        .name = "ST7123", .capture_source = "st7123-dsi-completed",
        .width = 720, .height = 1280, .density_dpi = CONFIG_PXA_TAB5_DENSITY_DPI,
        .lane_mbps = 965,
    },
    .init = disp_init_data_st7123, .init_count = TAB5_COUNT(disp_init_data_st7123),
    .dpi = {
        .dpi_clock_freq_mhz = 80.0f, .out_color_format = LCD_COLOR_FMT_RGB565,
        // The in-cell touch scans during vertical blanking: a shorter front
        // porch stops its reports.
        .video_timing = {
            .hsync_pulse_width = 2, .hsync_back_porch = 40, .hsync_front_porch = 40,
            .vsync_pulse_width = 2, .vsync_back_porch = 8, .vsync_front_porch = 220,
        },
    },
};

static const panel_config_t st7121 = {
    .profile = {
        .name = "ST7121", .capture_source = "st7121-dsi-completed",
        .width = 720, .height = 1280, .density_dpi = CONFIG_PXA_TAB5_DENSITY_DPI,
        .lane_mbps = 965,
    },
    .init = disp_init_data_st7121, .init_count = TAB5_COUNT(disp_init_data_st7121),
    .dpi = {
        .dpi_clock_freq_mhz = 80.0f, .out_color_format = LCD_COLOR_FMT_RGB565,
        .video_timing = {
            .hsync_pulse_width = 2, .hsync_back_porch = 40, .hsync_front_porch = 40,
            .vsync_pulse_width = 20, .vsync_back_porch = 24, .vsync_front_porch = 200,
        },
    },
};

static esp_err_t send_commands(esp_lcd_panel_io_handle_t io, const char *name,
                               const tab5_lcd_init_cmd_t *commands, size_t count)
{
    for (size_t i = 0; i < count; ++i) {
        const tab5_lcd_init_cmd_t *command = &commands[i];
        ESP_RETURN_ON_ERROR(esp_lcd_panel_io_tx_param(io, command->cmd, command->data, command->data_bytes),
                            "tab5_panel", "%s init command %02x", name, (unsigned)command->cmd);
        if (command->delay_ms) vTaskDelay(pdMS_TO_TICKS(command->delay_ms));
    }
    return ESP_OK;
}

esp_err_t m5stack_tab5_panel_create(m5stack_tab5_panel_variant_t variant,
                                    const m5stack_tab5_panel_profile_t **selected,
                                    esp_lcd_panel_handle_t *panel)
{
    const panel_config_t *config = variant == M5STACK_TAB5_PANEL_ILI9881C ? &ili9881c
        : variant == M5STACK_TAB5_PANEL_ST7121 ? &st7121 : &st7123;
    const m5stack_tab5_panel_profile_t *profile = &config->profile;
    // LDO_VO3 supplies the MIPI D-PHY and must be up before the bus exists.
    esp_ldo_channel_handle_t ldo = NULL;
    const esp_ldo_channel_config_t power = {.chan_id = 3, .voltage_mv = 2500};
    ESP_RETURN_ON_ERROR(esp_ldo_acquire_channel(&power, &ldo), "tab5_panel", "DSI power");
    esp_lcd_dsi_bus_handle_t bus = NULL;
    esp_lcd_panel_io_handle_t io = NULL;
    esp_err_t ret;
    const esp_lcd_dsi_bus_config_t bus_config = {
        .bus_id = 0, .num_data_lanes = 2, .lane_bit_rate_mbps = profile->lane_mbps,
    };
    ESP_GOTO_ON_ERROR(esp_lcd_new_dsi_bus(&bus_config, &bus), fail, "tab5_panel", "DSI bus");
    const esp_lcd_dbi_io_config_t command_config = {
        .virtual_channel = 0, .lcd_cmd_bits = 8, .lcd_param_bits = 8,
    };
    ESP_GOTO_ON_ERROR(esp_lcd_new_panel_io_dbi(bus, &command_config, &io), fail, "tab5_panel", "DSI commands");
    ESP_GOTO_ON_ERROR(send_commands(io, profile->name, config->prefix, config->prefix_count),
                      fail, "tab5_panel", "%s setup", profile->name);
    ESP_GOTO_ON_ERROR(send_commands(io, profile->name, config->init, config->init_count),
                      fail, "tab5_panel", "%s vendor table", profile->name);
    if (variant == M5STACK_TAB5_PANEL_ST7123) {
        // The vendor table ends with both scan directions reversed and the
        // vendor BSP then clears them again. Touch is reported unmirrored.
        static const uint8_t scan_normal = 0x00;
        ESP_GOTO_ON_ERROR(esp_lcd_panel_io_tx_param(io, 0x36, &scan_normal, 1),
                          fail, "tab5_panel", "ST7123 scan direction");
    }
    esp_lcd_dpi_panel_config_t dpi = config->dpi;
    dpi.dpi_clk_src = MIPI_DSI_DPI_CLK_SRC_DEFAULT;
    dpi.in_color_format = LCD_COLOR_FMT_RGB565;
    dpi.num_fbs = 2;
    dpi.video_timing.h_size = profile->width;
    dpi.video_timing.v_size = profile->height;
    ESP_GOTO_ON_ERROR(esp_lcd_new_panel_dpi(bus, &dpi, panel), fail, "tab5_panel", "DPI panel");
    esp_lcd_panel_io_del(io);
    *selected = profile;
    return ESP_OK;

fail:
    if (io) esp_lcd_panel_io_del(io);
    if (bus) esp_lcd_del_dsi_bus(bus);
    esp_ldo_release_channel(ldo);
    return ret;
}

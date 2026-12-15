// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <stdbool.h>
#include <esp_lcd_panel_io.h>
#include <esp_lcd_panel_ops.h>
#ifdef __cplusplus
extern "C" {
#endif
// Three display/touch populations share one PCB. There is no ID pin: the
// board identifies a unit by the touch controller that answers on I2C.
typedef enum {
    M5STACK_TAB5_PANEL_ILI9881C, // with a separate GT911 touch controller
    M5STACK_TAB5_PANEL_ST7123,   // in-cell touch
    M5STACK_TAB5_PANEL_ST7121,   // in-cell touch
} m5stack_tab5_panel_variant_t;

typedef struct {
    const char *name;
    const char *capture_source;
    uint16_t width, height, density_dpi;
    uint16_t lane_mbps;
    bool gt911_touch;
} m5stack_tab5_panel_profile_t;

// The caller releases LCD_RST through the IO expander before this call.
esp_err_t m5stack_tab5_panel_create(m5stack_tab5_panel_variant_t variant,
                                    const m5stack_tab5_panel_profile_t **profile,
                                    esp_lcd_panel_handle_t *panel);
#ifdef __cplusplus
}
#endif

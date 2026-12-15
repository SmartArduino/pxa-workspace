// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <stdbool.h>
#include <esp_lcd_panel_io.h>
#include <esp_lcd_panel_ops.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef struct {
    const char *name;
    const char *capture_source;
    uint16_t width, height, density_dpi;
    uint16_t lane_mbps;
    bool jadard_touch;
} espp4_a_panel_profile_t;

esp_err_t espp4_a_panel_create(bool detect_panel, const espp4_a_panel_profile_t **profile,
                              esp_lcd_panel_handle_t *panel);
#ifdef __cplusplus
}
#endif

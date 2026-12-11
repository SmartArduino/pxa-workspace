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
    uint16_t width, height, density_dpi;
    uint16_t lane_mbps;
    bool jadard;
} espp4_a_panel_profile_t;

const espp4_a_panel_profile_t *espp4_a_panel_profile(bool jadard);
esp_err_t espp4_a_panel_reset(void);
esp_err_t espp4_a_panel_create(const espp4_a_panel_profile_t *profile,
                                esp_lcd_panel_handle_t *panel);
#ifdef __cplusplus
}
#endif

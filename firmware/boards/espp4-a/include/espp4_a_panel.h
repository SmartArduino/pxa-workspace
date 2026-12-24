// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "espp4_a_panel_id.h"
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
    espp4_a_panel_id_t id;
} espp4_a_panel_profile_t;

esp_err_t espp4_a_panel_create(espp4_a_touch_id_fn probe_touch, void *context,
                              const espp4_a_panel_profile_t **profile,
                              esp_lcd_panel_handle_t *panel);
#ifdef __cplusplus
}
#endif

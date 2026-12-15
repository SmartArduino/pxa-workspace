// SPDX-License-Identifier: Apache-2.0
#pragma once
#ifdef __cplusplus
extern "C" {
#endif
int m5stack_tab5_lvgl_fill(void* descriptor);
#define LV_DRAW_SW_COLOR_BLEND_TO_RGB565(dsc) m5stack_tab5_lvgl_fill(dsc)
#ifdef __cplusplus
}
#endif

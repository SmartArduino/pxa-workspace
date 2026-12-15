// SPDX-License-Identifier: Apache-2.0
#pragma once
enum {
    DOIT_S31_LCD_WIDTH = 480,
    DOIT_S31_LCD_HEIGHT = 854,
#if PXA_DOIT_S31_PANEL_LONG_VFP
    // 160 MHz / ((2 + 7/9) * 2). The reference horizontal timing and
    // lower PCLK give the touch controller about 3.06 ms in 156 lines.
    DOIT_S31_LCD_PCLK_HZ = 28800000,
    DOIT_S31_LCD_HFP = 40,
#else
    // 160 MHz / ((2 + 2/9) * 2). 586 clocks per line is about 60 Hz.
    DOIT_S31_LCD_PCLK_HZ = 36000000,
    DOIT_S31_LCD_HFP = 61,
#endif
    DOIT_S31_LCD_HSYNC = 5,
    DOIT_S31_LCD_HBP = 40,
    DOIT_S31_LCD_VSYNC = 5,
    DOIT_S31_LCD_VBP = 9,
    DOIT_S31_LCD_LINE_LIMIT = 1024,
    DOIT_S31_LCD_VFP = DOIT_S31_LCD_LINE_LIMIT - DOIT_S31_LCD_HEIGHT -
                      DOIT_S31_LCD_VSYNC - DOIT_S31_LCD_VBP,
    DOIT_S31_LCD_TOTAL_LINES = DOIT_S31_LCD_HEIGHT + DOIT_S31_LCD_VSYNC +
                               DOIT_S31_LCD_VBP + DOIT_S31_LCD_VFP,
    DOIT_S31_LCD_LINE_CLOCKS = DOIT_S31_LCD_WIDTH + DOIT_S31_LCD_HSYNC +
                              DOIT_S31_LCD_HBP + DOIT_S31_LCD_HFP,
    DOIT_S31_LCD_PERIOD_US = (DOIT_S31_LCD_LINE_CLOCKS * DOIT_S31_LCD_TOTAL_LINES * 1000000ULL +
                             DOIT_S31_LCD_PCLK_HZ / 2) / DOIT_S31_LCD_PCLK_HZ,
};

#ifdef __cplusplus
namespace doit_s31 {
inline constexpr int kBacklight = 37, kBoot = 61, kSdPower = 14;
}
#endif

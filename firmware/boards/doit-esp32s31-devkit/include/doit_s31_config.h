// SPDX-License-Identifier: Apache-2.0
#pragma once
enum {
    DOIT_S31_LCD_WIDTH = 480,
    DOIT_S31_LCD_HEIGHT = 854,
    DOIT_S31_LCD_PCLK_HZ = 36000000,
    DOIT_S31_LCD_HSYNC = 5,
    DOIT_S31_LCD_HBP = 40,
    DOIT_S31_LCD_HFP = 61, // 586 pixel clocks per line at a 60 Hz frame rate.
    DOIT_S31_LCD_VSYNC = 5,
    DOIT_S31_LCD_VBP = 9,
    DOIT_S31_LCD_VFP = 156,
    DOIT_S31_LCD_TOTAL_LINES = DOIT_S31_LCD_HEIGHT + DOIT_S31_LCD_VSYNC +
                               DOIT_S31_LCD_VBP + DOIT_S31_LCD_VFP,
};

#ifdef __cplusplus
namespace doit_s31 {
inline constexpr int kBacklight = 37, kBoot = 61, kSdPower = 14;
}
#endif

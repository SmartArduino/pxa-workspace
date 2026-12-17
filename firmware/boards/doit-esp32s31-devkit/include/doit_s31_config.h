// SPDX-License-Identifier: Apache-2.0
#pragma once
enum {
    DOIT_S31_LCD_WIDTH = 480,
    DOIT_S31_LCD_HEIGHT = 854,
    // 两档共用 565×1024 时序，只改 PCLK。触摸用下面的周期预测前消隐，
    // 改分频后必须核对实测 VSYNC，不能把 UI 帧率当成屏幕扫描频率。
#if PXA_DOIT_S31_PANEL_LONG_VFP
    DOIT_S31_LCD_PCLK_HZ = 28800000,
#else
    DOIT_S31_LCD_PCLK_HZ = 34713600, // 565 clocks x 1024 lines x 60 Hz
#endif
    DOIT_S31_LCD_HFP = 40,
    DOIT_S31_LCD_HSYNC = 5,
    DOIT_S31_LCD_HBP = 40,
    DOIT_S31_LCD_VSYNC = 5,
    // 本模组 VBP=9 时底部约 3 行回卷到顶部。将 3 行归还 VFP，
    // 保持总行数 1024。勿用触摸坐标偏移补偿，换屏后用上下标尺复核。
    DOIT_S31_LCD_VBP = 6,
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

// SPDX-License-Identifier: Apache-2.0
#pragma once

// The LCD, touch and camera resets, the speaker amplifier and every power
// rail enable are on the two I2C IO expanders: see m5stack_tab5_power.cc.
#define PXA_TAB5_BACKLIGHT_GPIO 22
#define PXA_TAB5_I2C_SDA_GPIO 31
#define PXA_TAB5_I2C_SCL_GPIO 32
#define PXA_TAB5_TOUCH_IRQ_GPIO 23
#define PXA_TAB5_AUDIO_MCLK_GPIO 30
#define PXA_TAB5_AUDIO_BCLK_GPIO 27
#define PXA_TAB5_AUDIO_WS_GPIO 29
#define PXA_TAB5_AUDIO_DOUT_GPIO 26
#define PXA_TAB5_AUDIO_DIN_GPIO 28
#define PXA_TAB5_MODEL "m5stack-tab5"
#define PXA_TAB5_WIFI_PREFIX "PXA-Tab5"

// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "esp_rom_gpio.h"
#include "hal/gpio_ll.h"
#include "hal/gpio_types.h"
#include "soc/gpio_sig_map.h"

#define KORVO_RGB_LED GPIO_NUM_37

// GPIO37 drives a non-inverting, pulled-up level shifter on the Korvo-1.
// Set the latch before enabling the output or releasing a retained pad hold.
static inline void korvo_ws2812_drive_low(void)
{
    gpio_ll_set_level(&GPIO, KORVO_RGB_LED, 0);
    gpio_ll_func_sel(&GPIO, KORVO_RGB_LED, PIN_FUNC_GPIO);
    esp_rom_gpio_connect_out_signal(KORVO_RGB_LED, SIG_GPIO_OUT_IDX, false, false);
    gpio_ll_od_disable(&GPIO, KORVO_RGB_LED);
    gpio_ll_pullup_dis(&GPIO, KORVO_RGB_LED);
    gpio_ll_pulldown_en(&GPIO, KORVO_RGB_LED);
    gpio_ll_input_enable(&GPIO, KORVO_RGB_LED); // Allow a pad-level check after latching black.
    gpio_ll_output_enable(&GPIO, KORVO_RGB_LED);
    gpio_ll_hold_dis(&GPIO, KORVO_RGB_LED);
}

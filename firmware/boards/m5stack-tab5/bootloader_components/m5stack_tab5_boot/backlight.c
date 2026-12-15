// SPDX-License-Identifier: Apache-2.0
#include "esp_rom_gpio.h"
#include "hal/gpio_ll.h"
#include "soc/gpio_sig_map.h"

#include "m5stack_tab5_pins.h"

// ESP-IDF's bootloader linker explicitly retains this hook object.
void bootloader_hooks_include(void) {}

void bootloader_before_init(void) {
    // No heap, scheduler or initialized BSS is available here. Keep the
    // active-high backlight dark before flash verification and app startup.
    const int pin = PXA_TAB5_BACKLIGHT_GPIO;
    gpio_ll_set_level(&GPIO, pin, 0);
    gpio_ll_func_sel(&GPIO, pin, PIN_FUNC_GPIO);
    esp_rom_gpio_connect_out_signal(pin, SIG_GPIO_OUT_IDX, false, false);
    gpio_ll_pullup_dis(&GPIO, pin);
    gpio_ll_pulldown_en(&GPIO, pin);
    gpio_ll_output_enable(&GPIO, pin);
}

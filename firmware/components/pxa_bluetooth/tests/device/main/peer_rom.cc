// SPDX-License-Identifier: Apache-2.0
#include "esp_mosaico_usb_restart.h"
#include "driver/gpio.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "hal/usb_utmi_ll.h"

extern "C" [[noreturn]] void pxa_peer_rom(void)
{
    // The standalone probe never starts QSPI, expansions, or TinyUSB. Apply
    // the board's download strapping and reuse its final ROM restart hook.
    gpio_set_level(GPIO_NUM_60, 1);
    gpio_set_level(GPIO_NUM_36, 1);
    gpio_config_t outputs = {};
    outputs.pin_bit_mask = (1ULL << GPIO_NUM_60) | (1ULL << GPIO_NUM_36);
    outputs.mode = GPIO_MODE_OUTPUT;
    gpio_config(&outputs);
    vTaskDelay(pdMS_TO_TICKS(150));
    usb_utmi_ll_enable_bus_clock(true);
    usb_utmi_ll_reset_register();
    EspMosaicoRestartToUsbDownload();
}

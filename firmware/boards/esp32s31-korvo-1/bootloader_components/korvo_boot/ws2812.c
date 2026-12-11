// SPDX-License-Identifier: Apache-2.0
#include "korvo_ws2812.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "hal/rmt_ll.h"

// The S31 linker script exports the base of channel 0's RMT symbol RAM.
extern volatile uint32_t RMTMEM[];
enum { LED_CHANNEL = 0, RESET_TICKS = 3000 }; // 300 us at 10 MHz

void bootloader_hooks_include(void) {}

void bootloader_before_init(void)
{
    korvo_ws2812_drive_low();
}

void bootloader_after_init(void)
{
    // The bootloader exclusively owns RMT here. Use the crystal so pulse
    // lengths are independent of the CPU clock, cache and instruction timing.
    rmt_ll_enable_bus_clock(0, true);
    rmt_ll_reset_register(0);
    rmt_ll_set_group_clock_src(&RMT, LED_CHANNEL, RMT_CLK_SRC_XTAL, 1, 1, 0);
    rmt_ll_enable_group_clock(&RMT, true);
    rmt_ll_mem_force_power_on(&RMT);
    rmt_ll_enable_mem_access_nonfifo(&RMT, true);
    rmt_ll_tx_set_channel_clock_div(&RMT, LED_CHANNEL, 4); // 40 MHz / 4
    rmt_ll_tx_set_mem_blocks(&RMT, LED_CHANNEL, 1);
    rmt_ll_tx_enable_carrier_modulation(&RMT, LED_CHANNEL, false);
    rmt_ll_tx_fix_idle_level(&RMT, LED_CHANNEL, 0, true);
    rmt_ll_tx_reset_channels_clock_div(&RMT, 1U << LED_CHANNEL);
    rmt_ll_tx_reset_pointer(&RMT, LED_CHANNEL);
    const rmt_symbol_word_t reset = {.duration0 = RESET_TICKS / 2, .duration1 = RESET_TICKS / 2};
    const rmt_symbol_word_t zero = {.level0 = 1, .duration0 = 3, .level1 = 0, .duration1 = 9};
    RMTMEM[0] = reset.val;
    for (unsigned i = 1; i <= 24; ++i) RMTMEM[i] = zero.val;
    RMTMEM[25] = reset.val;
    RMTMEM[26] = 0;
    rmt_ll_clear_interrupt_status(&RMT, RMT_LL_EVENT_TX_DONE(LED_CHANNEL));
    esp_rom_gpio_connect_out_signal(KORVO_RGB_LED, RMT_SIG_OUT0_IDX, false, false);
    rmt_ll_tx_start(&RMT, LED_CHANNEL);
    const uint32_t done = RMT_LL_EVENT_TX_DONE(LED_CHANNEL);
    for (unsigned i = 0; i < 200 && !(rmt_ll_tx_get_interrupt_status_raw(&RMT, LED_CHANNEL) & done); ++i) {
        esp_rom_delay_us(10);
    }
    const bool sent = (rmt_ll_tx_get_interrupt_status_raw(&RMT, LED_CHANNEL) & done) != 0;
    korvo_ws2812_drive_low();
    gpio_ll_hold_en(&GPIO, KORVO_RGB_LED);
    rmt_ll_mem_power_by_pmu(&RMT);
    rmt_ll_enable_group_clock(&RMT, false);
    rmt_ll_reset_register(0);
    rmt_ll_enable_bus_clock(0, false);
    if (!sent) {
        ESP_LOGW("korvo_led", "Boot black frame timed out, application will retry");
    } else {
        ESP_LOGI("korvo_led", "Boot black frame sent, GPIO37 held low");
    }
}

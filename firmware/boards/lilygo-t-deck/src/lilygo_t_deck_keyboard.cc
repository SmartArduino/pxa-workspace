// SPDX-License-Identifier: MIT
#include "lilygo_t_deck_keyboard.h"
#include <esp_log.h>

namespace {
constexpr char kTag[] = "tdeck_keyboard";
constexpr uint32_t kPollMs = 20, kProbeMs = 1000;
}

bool LilygoTDeckKeyboard::Initialize(i2c_master_bus_handle_t bus) {
    if (!bus) return false;
    bus_ = bus;
    // The keyboard firmware runs its I2C slave at 100 kHz.
    const i2c_device_config_t device = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = lilygo_t_deck::kKeyboardAddress,
        .scl_speed_hz = 100000,
        // The keyboard MCU answers from an interrupt handler and may hold SCL.
        .scl_wait_us = 20000,
    };
    // The ESP32-C3 needs up to half a second after power-on; Poll() finds it.
    return i2c_master_bus_add_device(bus_, &device, &device_) == ESP_OK;
}

uint8_t LilygoTDeckKeyboard::Poll(uint32_t now_ms) {
    if (!device_) return 0;
    if (!online_) {
        if (probe_tick_ && now_ms - probe_tick_ < kProbeMs) return 0;
        probe_tick_ = now_ms ? now_ms : 1;
        if (i2c_master_probe(bus_, lilygo_t_deck::kKeyboardAddress, 20) != ESP_OK) {
            if (!announced_) ESP_LOGW(kTag, "Keyboard not answering at 0x55 yet");
            announced_ = true;
            return 0;
        }
        online_ = true;
        announced_ = false;
        ESP_LOGI(kTag, "Keyboard ready at 0x55, key mode");
    }
    if (now_ms - poll_tick_ < kPollMs) return 0;
    poll_tick_ = now_ms;
    uint8_t key = 0;
    // Read exactly one byte: longer reads belong to the optional raw mode.
    if (i2c_master_receive(device_, &key, 1, 20) != ESP_OK) {
        // One missed read only costs that poll; a run of them means it is gone.
        if (++failures_ < kMaxFailures) return 0;
        failures_ = 0;
        online_ = false;
        probe_tick_ = now_ms ? now_ms : 1;
        ESP_LOGW(kTag, "Keyboard read failed; probing again");
        return 0;
    }
    failures_ = 0;
    return key;
}

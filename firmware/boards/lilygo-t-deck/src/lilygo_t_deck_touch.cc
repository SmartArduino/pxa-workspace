// SPDX-License-Identifier: MIT
#include "lilygo_t_deck_touch.h"
#include <algorithm>
#include <driver/gpio.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <sdkconfig.h>

namespace {
constexpr char kTag[] = "tdeck_touch";
constexpr uint8_t kAddresses[] = {0x5d, 0x14};
constexpr uint16_t kProductId = 0x8140, kStatus = 0x814e, kContacts = 0x814f;
constexpr int kTimeoutMs = 20;
}

bool LilygoTDeckTouch::ReadRegister(uint16_t reg, uint8_t* data, size_t size) {
    const uint8_t address[] = {uint8_t(reg >> 8), uint8_t(reg)};
    return device_ && i2c_master_transmit_receive(device_, address, sizeof(address),
                                                  data, size, kTimeoutMs) == ESP_OK;
}

bool LilygoTDeckTouch::WriteRegister(uint16_t reg, uint8_t value) {
    const uint8_t bytes[] = {uint8_t(reg >> 8), uint8_t(reg), value};
    return device_ && i2c_master_transmit(device_, bytes, sizeof(bytes), kTimeoutMs) == ESP_OK;
}

bool LilygoTDeckTouch::Initialize(i2c_master_bus_handle_t bus) {
    using namespace lilygo_t_deck;
    if (!bus) return false;
    const gpio_config_t interrupt = {
        .pin_bit_mask = 1ULL << kTouchInterrupt, .mode = GPIO_MODE_INPUT,
    };
    if (gpio_config(&interrupt) != ESP_OK) return false;
    for (int attempt = 0; attempt < 3 && !address_; ++attempt) {
        if (attempt == 1) {
            // Without a reset line a sleeping controller only wakes from a
            // short high level on INT, as the vendor's current firmware does.
            gpio_set_direction(gpio_num_t(kTouchInterrupt), GPIO_MODE_OUTPUT);
            gpio_set_level(gpio_num_t(kTouchInterrupt), 1);
            vTaskDelay(pdMS_TO_TICKS(8));
            gpio_set_direction(gpio_num_t(kTouchInterrupt), GPIO_MODE_INPUT);
        }
        if (attempt) vTaskDelay(pdMS_TO_TICKS(100));
        for (const uint8_t candidate : kAddresses)
            if (i2c_master_probe(bus, candidate, 50) == ESP_OK) { address_ = candidate; break; }
    }
    if (!address_) return false;
    const i2c_device_config_t device = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7, .device_address = address_,
        .scl_speed_hz = CONFIG_PXA_TDECK_TOUCH_I2C_HZ,
    };
    if (i2c_master_bus_add_device(bus, &device, &device_) != ESP_OK) {
        address_ = 0;
        return false;
    }
    // Product id (ASCII), firmware version and the configured resolution.
    uint8_t info[10]{};
    if (!ReadRegister(kProductId, info, sizeof(info))) {
        (void)i2c_master_bus_rm_device(device_);
        device_ = nullptr;
        address_ = 0;
        return false;
    }
    char product[5]{};
    for (int i = 0; i < 4; ++i) product[i] = info[i] >= 0x20 && info[i] < 0x7f ? char(info[i]) : '\0';
    (void)WriteRegister(kStatus, 0);
    ESP_LOGI(kTag, "GT%s ready: address=0x%02x firmware=0x%04x resolution=%ux%u, "
             "SDA=%d SCL=%d, %d kHz, polled",
             product, address_, unsigned(info[4] | (info[5] << 8)),
             unsigned(info[6] | (info[7] << 8)), unsigned(info[8] | (info[9] << 8)),
             kI2cSda, kI2cScl, CONFIG_PXA_TDECK_TOUCH_I2C_HZ / 1000);
    return true;
}

bool LilygoTDeckTouch::Read(lilygo_t_deck::LandscapeRotation rotation, bool tracking,
                            lilygo_t_deck::TouchReport& report, bool& fresh) {
    using namespace lilygo_t_deck;
    fresh = false;
    // While released the status byte alone tells whether a scan is pending.
    // Once a contact is tracked, read status and coordinates in one transfer.
    uint8_t bytes[1 + 2 * kTouchRecordBytes]{};
    if (!ReadRegister(kStatus, bytes, tracking ? sizeof(bytes) : 1)) return false;
    if (!(bytes[0] & 0x80)) return true;
    const size_t contacts = bytes[0] & 0x0f;
    bool valid = contacts <= 5;
    if (valid && contacts && !tracking)
        valid = ReadRegister(kContacts, bytes + 1, std::min(contacts, size_t(2)) * kTouchRecordBytes);
    // Acknowledge the scan even when it could not be used.
    const bool cleared = WriteRegister(kStatus, 0);
    if (!valid || !cleared) return false;
    if (!DecodeTouchReport(bytes + 1, std::min(contacts, size_t(2)), rotation, report)) return false;
    fresh = true;
    return true;
}

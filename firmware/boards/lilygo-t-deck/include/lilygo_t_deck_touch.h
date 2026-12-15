#pragma once
// SPDX-License-Identifier: MIT
#include "lilygo_t_deck_touch_report.h"
#include <driver/i2c_master.h>

// Goodix GT911 on the shared I2C bus. The T-Deck wires neither a reset line
// nor a dependable interrupt, so the controller is probed at both addresses
// and polled through its status register.
class LilygoTDeckTouch {
public:
    bool Initialize(i2c_master_bus_handle_t bus);
    // False on a bus error. `fresh` is false when the controller has not
    // completed a new scan since the previous read; `report` is then untouched.
    bool Read(lilygo_t_deck::LandscapeRotation rotation, bool tracking,
              lilygo_t_deck::TouchReport& report, bool& fresh);
    uint8_t address() const { return address_; }
private:
    bool ReadRegister(uint16_t reg, uint8_t* data, size_t size);
    bool WriteRegister(uint16_t reg, uint8_t value);
    i2c_master_dev_handle_t device_ = nullptr;
    uint8_t address_ = 0;
};

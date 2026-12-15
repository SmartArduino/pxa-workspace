// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <atomic>
#include <cstdint>
#include <driver/i2c_master.h>
#include "m5stack_tab5_panel.h"

// Owns the system I2C bus and the devices on it that gate the rest of the
// board: two PI4IOE5V6408 IO expanders (power rails, reset lines, charger
// control) and the INA226 battery monitor.
class Tab5Power {
public:
    struct Battery {
        bool valid = false, charging = false;
        uint8_t percent = 0;
        uint16_t millivolts = 0;
    };
    // Creates the bus and programs both expanders. The LCD and touch resets
    // stay asserted until ReleaseResetsAndDetect().
    bool Initialize();
    i2c_master_bus_handle_t bus() const { return bus_; }
    // Returns the display fitted to this unit. `gt911_address` receives the
    // GT911's I2C address on ILI9881C units and zero otherwise.
    m5stack_tab5_panel_variant_t ReleaseResetsAndDetect(uint8_t* gt911_address);
    bool SetSpeaker(bool on);
    // Call once a second: the monitor is read on every fifth call.
    void PollBattery();
    Battery battery() const;
private:
    i2c_master_bus_handle_t bus_ = nullptr;
    i2c_master_dev_handle_t rails_ = nullptr, supply_ = nullptr, monitor_ = nullptr;
    std::atomic<uint32_t> battery_{0};
    uint32_t polls_ = 0;
};

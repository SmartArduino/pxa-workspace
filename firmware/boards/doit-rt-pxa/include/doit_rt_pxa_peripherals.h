// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstdint>

struct DoitRtPxaPower {
    uint8_t percent;
    bool battery_valid;
    bool usb_valid;
    bool usb_connected;
    bool charging;
};

void DoitRtPxaInitializePeripherals();
void DoitRtPxaPollPower();
DoitRtPxaPower DoitRtPxaGetPower();

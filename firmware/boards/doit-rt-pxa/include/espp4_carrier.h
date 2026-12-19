// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "espp4_pins.h"
#include "doit_rt_pxa_input.h"
#include "doit_rt_pxa_peripherals.h"
#include <pxsys/system_status.h>

namespace espp4_a {

struct Carrier {
    static constexpr char kTag[] = "doit_rt_pxa";
    static constexpr bool kDetectPanel = false;
    // Keep the boost converter off until the radio has powered up.
    static constexpr bool kDelayBacklight = true;
    static constexpr unsigned kBrightness = 45;
    static constexpr bool kRasterWorker = false;
    static constexpr bool kHasGamepad = true;
    static constexpr bool kWakeOnPress = true;

    static bool InitializeTransport() { return true; }  // Native USB Serial/JTAG.
    bool InitializeInputs() {
        if (!gamepad_.Initialize()) return false;
        DoitRtPxaInitializePeripherals();
        return true;
    }
    static bool StartCamera() { return true; }
    static void PollPower() { DoitRtPxaPollPower(); }
    static void UpdatePower(pxsys_system_status_snapshot_t& status) {
        const auto power = DoitRtPxaGetPower();
        status.battery_valid = power.battery_valid;
        status.battery_percent = power.percent;
        status.external_power_supported = power.usb_valid;
        status.external_power_connected = power.usb_connected;
        status.charging = power.charging;
    }
    uint32_t Buttons() const { return gamepad_.Read(); }
    void PollGamepad(pxsys_reference_lvgl* ui, uint32_t raw, uint32_t now, bool blocked) {
        gamepad_.Poll(ui, raw, now, blocked);
    }
    static void Describe(pxa_host_interaction_t& descriptor, int8_t contacts) {
        descriptor.vendor = "DOIT";
        descriptor.hardware_revision = "1.0";
        descriptor.profile_id = "pxa.reference.doit-rt-pxa.inputs";
        DoitRtPxaInput::Describe(descriptor, contacts);
    }

private:
    DoitRtPxaInput gamepad_;
};

}  // namespace espp4_a

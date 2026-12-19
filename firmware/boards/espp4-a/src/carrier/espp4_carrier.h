// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "espp4_pins.h"
#include "espp4_a_camera.h"
#include "espp4_a_usb.h"
#include <pxa/pxa_host_interaction.h>
#include <pxsys/system_status.h>

struct pxsys_reference_lvgl;

namespace espp4_a {

// SmartArduino development carrier. The shared port binds one carrier at build
// time, so a scanout or input event never needs a runtime board lookup.
struct Carrier {
    static constexpr char kTag[] = "espp4_a";
    static constexpr bool kDetectPanel = true;
    static constexpr bool kDelayBacklight = false;
    static constexpr unsigned kBrightness = 75;
    static constexpr bool kRasterWorker = true;
    static constexpr bool kHasGamepad = false;
    static constexpr bool kWakeOnPress = false;

    static bool InitializeTransport() { return Espp4AInitializeUsb(); }
    static bool InitializeInputs() { return true; }
    static bool StartCamera() { return Espp4AInitializeCamera(); }
    static void PollPower() {}
    static void UpdatePower(pxsys_system_status_snapshot_t&) {}
    static uint32_t Buttons() { return 0; }
    static void PollGamepad(pxsys_reference_lvgl*, uint32_t, uint32_t, bool) {}

    static void Describe(pxa_host_interaction_t& descriptor, int8_t contacts) {
        static constexpr pxa_interaction_control_t controls[] = {{"touchscreen", "触摸屏"}};
        static constexpr pxa_interaction_binding_t bindings[] = {
            {"tap", "touchscreen", PXA_INTERACTION_TAP, 0, -1}};
        static constexpr pxa_interaction_mode_t modes[] = {{"touch", "touch", bindings, 1}};
        descriptor.vendor = "unknown";
        descriptor.hardware_revision = "unknown";
        descriptor.profile_id = "pxa.reference.espp4-a.touch";
        descriptor.touch = 1;
        descriptor.max_contacts = contacts;
        descriptor.controls = controls;
        descriptor.control_count = 1;
        descriptor.modes = modes;
        descriptor.mode_count = 1;
    }
};

}  // namespace espp4_a

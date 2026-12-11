// SPDX-License-Identifier: Apache-2.0
#include "doit_rt_pxa_input.h"

#include <driver/gpio.h>
#include <esp_log.h>
#include <pxa/pxa_host.h>
#include <pxa/ui.h>
#include <pxsys/reference_lvgl.h>

namespace {
struct Button {
    gpio_num_t pin;
    uint32_t bit;
    pxa_interaction_control_t control;
};
constexpr auto kButtons = std::to_array<Button>({
    {GPIO_NUM_48, PXA_UI_CONTROLLER_UP, {"up", "上"}},
    {GPIO_NUM_45, PXA_UI_CONTROLLER_DOWN, {"down", "下"}},
    {GPIO_NUM_49, PXA_UI_CONTROLLER_LEFT, {"left", "左"}},
    {GPIO_NUM_46, PXA_UI_CONTROLLER_RIGHT, {"right", "右"}},
    {GPIO_NUM_8, PXA_UI_CONTROLLER_A, {"a", "A"}},
    {GPIO_NUM_9, PXA_UI_CONTROLLER_B, {"b", "B"}},
    {GPIO_NUM_10, PXA_UI_CONTROLLER_X, {"x", "C"}},
    {GPIO_NUM_11, PXA_UI_CONTROLLER_Y, {"y", "D"}},
    {GPIO_NUM_5, PXA_UI_CONTROLLER_START, {"start", "右功能键"}},
    {GPIO_NUM_52, PXA_UI_CONTROLLER_SELECT, {"select", "左功能键"}},
    {GPIO_NUM_7, PXA_UI_CONTROLLER_R, {"r", "右肩键"}},
});
}

void DoitRtPxaInput::Describe(pxa_host_interaction_t& descriptor, int8_t touch_contacts) {
    static constexpr auto controls = [] {
        std::array<pxa_interaction_control_t, kButtons.size() + 1> entries{};
        for (size_t i = 0; i < kButtons.size(); ++i) entries[i] = kButtons[i].control;
        entries.back() = {"touchscreen", "触摸屏"};
        return entries;
    }();
    static constexpr auto controller = [] {
        std::array<pxa_interaction_binding_t, kButtons.size()> entries{};
        for (size_t i = 0; i < kButtons.size(); ++i) {
            const char* id = kButtons[i].control.id;
            entries[i] = {id, id, PXA_INTERACTION_PRESS | PXA_INTERACTION_RELEASE |
                                  PXA_INTERACTION_HOLD, -2, -1};
        }
        return entries;
    }();
    static constexpr pxa_interaction_binding_t touch[] = {
        {"tap", "touchscreen", PXA_INTERACTION_TAP, 0, -1},
    };
    static constexpr pxa_interaction_mode_t modes[] = {
        {"controller", "controller", controller.data(), controller.size()},
        {"touch", "touch", touch, std::size(touch)},
    };
    descriptor.controls = controls.data();
    descriptor.control_count = touch_contacts > 0 ? controls.size() : kButtons.size();
    descriptor.modes = modes;
    descriptor.mode_count = touch_contacts > 0 ? std::size(modes) : 1;
    descriptor.touch = touch_contacts > 0 ? 1 : -1;
    descriptor.max_contacts = touch_contacts > 0 ? touch_contacts : -1;
}

bool DoitRtPxaInput::Initialize() {
    gpio_config_t pins = {.mode = GPIO_MODE_INPUT, .pull_up_en = GPIO_PULLUP_ENABLE};
    for (const auto& button : kButtons) pins.pin_bit_mask |= 1ULL << button.pin;
    return gpio_config(&pins) == ESP_OK;
}

uint32_t DoitRtPxaInput::Read() const {
    uint32_t buttons = 0;
    for (const auto& button : kButtons)
        if (!gpio_get_level(button.pin)) buttons |= button.bit;
    return buttons;
}

void DoitRtPxaInput::Poll(pxsys_reference_lvgl* ui, uint32_t raw, uint32_t now, bool blocked) {
    static_assert(kButtons.size() == std::tuple_size_v<decltype(changed_at_)>);
#if PXA_DOIT_RT_PXA_INPUT_DIAGNOSTICS
    static uint32_t diagnostic_last = ~0u;
    if (raw != diagnostic_last) {
        diagnostic_last = raw;
        ESP_LOGI("rt_pxa_input", "buttons=0x%03lx", static_cast<unsigned long>(raw));
    }
#endif
    const uint32_t changed = candidate_ ^ raw;
    candidate_ = raw;
    for (size_t i = 0; i < kButtons.size(); ++i) {
        const uint32_t bit = kButtons[i].bit;
        if (changed & bit) changed_at_[i] = now;
        if (now - changed_at_[i] >= 12) stable_ = (stable_ & ~bit) | (raw & bit);
    }

    if (blocked && (raw || stable_)) swallow_until_release_ = true;
    if (!raw && !stable_) swallow_until_release_ = false;
    const uint32_t active = blocked || swallow_until_release_ ? 0 : stable_;
    const bool consumed = ui && pxsys_reference_lvgl_handle_gamepad(ui, active);
    const uint32_t report = consumed ? 0 : active;
    if (reported_connected_ && report == reported_ &&
        (now - report_at_ < 50 || !pxa_host_accepts_controller_input())) return;
    if (pxa_host_post_controller_state(0, true, report)) {
        reported_connected_ = true;
        reported_ = report;
        report_at_ = now;
    }
}

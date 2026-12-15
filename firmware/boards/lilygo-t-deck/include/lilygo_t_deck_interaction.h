#pragma once
// SPDX-License-Identifier: MIT
#include "lilygo_t_deck_config.h"
#include <pxa/pxa_host_interaction.h>
#include <algorithm>
#include <iterator>

namespace lilygo_t_deck {
// These tables describe the product routes, not PXADB's injected pointers.
// Trackball directions and keyboard keys arrive as short presses; only the
// trackball click can be held.
inline constexpr pxa_interaction_control_t kPhysicalControls[] = {
    {"up", "轨迹球上 / W"}, {"down", "轨迹球下 / S"},
    {"left", "轨迹球左 / A"}, {"right", "轨迹球右 / D"},
    {"a", "轨迹球按下 / K"}, {"b", "J"}, {"start", "回车"}, {"select", "空格"},
    {"x", "I"}, {"y", "U"}, {"l", "Q"}, {"r", "E"},
    {"back", "退格"}, {"home", "Alt+C"}, {"touchscreen", "触摸屏"},
};
inline constexpr uint32_t kEdges = PXA_INTERACTION_PRESS | PXA_INTERACTION_RELEASE;
inline constexpr pxa_interaction_binding_t kControllerBindings[] = {
    {"up", "up", kEdges, -2, -1},
    {"down", "down", kEdges, -2, -1},
    {"left", "left", kEdges, -2, -1},
    {"right", "right", kEdges, -2, -1},
    {"a", "a", kEdges | PXA_INTERACTION_HOLD, -2, -1},
    {"b", "b", kEdges, -2, -1},
    {"start", "start", kEdges, -2, -1},
    {"select", "select", kEdges, -2, -1},
    {"x", "x", kEdges, -2, -1},
    {"y", "y", kEdges, -2, -1},
    {"l", "l", kEdges, -2, -1},
    {"r", "r", kEdges, -2, -1},
};
inline constexpr pxa_interaction_binding_t kFocusBindings[] = {
    {"up", "up", kEdges, 0, -1},
    {"down", "down", kEdges, 0, -1},
    {"left", "left", kEdges, 0, -1},
    {"right", "right", kEdges, 0, -1},
    {"confirm", "a", kEdges | PXA_INTERACTION_TAP, 0, -1},
    {"back", "b", PXA_INTERACTION_PRESS, 0, -1},
};
inline constexpr pxa_interaction_binding_t kTouchBindings[] = {
    {"tap", "touchscreen", PXA_INTERACTION_TAP, 0, -1},
};
inline constexpr pxa_interaction_mode_t kPhysicalModes[] = {
    {"controller", "controller", kControllerBindings, std::size(kControllerBindings)},
    {"focus", "focus", kFocusBindings, std::size(kFocusBindings)},
    {"touch", "touch", kTouchBindings, std::size(kTouchBindings)},
};
inline constexpr pxa_interaction_reserved_t kSystemReservations[] = {
    {"back", "press", "system.back", 0},
    {"home", "press", "system.home", 0},
};

inline unsigned PhysicalTouchContacts(bool initialized, bool first, bool second) {
    return !initialized || !first ? 0u : second ? 2u : 1u;
}

inline pxa_host_interaction_t InteractionDescription(
    const char* firmware_id, const char* version, const char* build_id,
    bool touch_enabled, unsigned physical_contacts) {
    const int8_t contacts = static_cast<int8_t>(std::min(physical_contacts, 2u));
    const bool touch = touch_enabled && contacts > 0;
    return {
        .struct_size = sizeof(pxa_host_interaction_t),
        .vendor = "LilyGo", .model = "lilygo-t-deck", .hardware_revision = "unknown",
        .firmware_id = firmware_id, .firmware_version = version, .build_id = build_id,
        .profile_id = "pxa.reference.lilygo-t-deck.inputs", .revision = 1,
        .width = kWidth, .height = kHeight, .shape = "rectangle",
        .touch = static_cast<int8_t>(touch ? 1 : touch_enabled ? -1 : 0),
        // Short presses from the trackball and keyboard cannot form chords.
        .simultaneous = -1,
        .max_contacts = static_cast<int8_t>(touch ? contacts : touch_enabled ? -1 : 0),
        .controls = kPhysicalControls,
        .control_count = static_cast<uint32_t>(std::size(kPhysicalControls) - (touch ? 0 : 1)),
        .modes = kPhysicalModes,
        .mode_count = static_cast<uint32_t>(std::size(kPhysicalModes) - (touch ? 0 : 1)),
        .exclusive = nullptr, .exclusive_count = 0,
        .reserved = kSystemReservations, .reserved_count = std::size(kSystemReservations),
        .runtime_context = nullptr, .context = nullptr,
    };
}
}

#pragma once
// SPDX-License-Identifier: MIT
#include "lilygo_t_deck_config.h"
#include "lilygo_t_deck_rotation.h"
#include <algorithm>
#include <array>

namespace lilygo_t_deck {
struct TouchPoint {
    uint8_t id = 0xff;
    uint16_t x = 0, y = 0;
    bool pressed = false;
};
struct TouchReport {
    std::array<TouchPoint, 2> points{};
    size_t count = 0;
};

inline constexpr size_t kTouchRecordBytes = 8;

// GT911 contact records from register 0x814f: track id, x and y as
// little-endian 16-bit values, contact size, one reserved byte. The sensor
// reports in the panel's native portrait frame (240x320).
inline bool DecodeTouchReport(const uint8_t* records, size_t contacts,
                              LandscapeRotation rotation, TouchReport& output) {
    output = {};
    if (!records && contacts) return false;
    for (size_t i = 0; i < contacts && output.count < output.points.size(); ++i) {
        const auto* point = records + i * kTouchRecordBytes;
        const uint8_t id = point[0];
        const int x = std::min(int(point[1] | (point[2] << 8)), kTouchNativeWidth - 1);
        const int y = std::min(int(point[3] | (point[4] << 8)), kTouchNativeHeight - 1);
        bool duplicate = false;
        for (size_t previous = 0; previous < output.count; ++previous)
            duplicate |= output.points[previous].id == id;
        if (duplicate) continue;
        auto& decoded = output.points[output.count++];
        decoded.id = id;
        decoded.pressed = true;
        // Landscape (x, y) = (raw_y, 239 - raw_x) in the default orientation.
        decoded.x = uint16_t(rotation == LandscapeRotation::Deg270 ? y : kWidth - 1 - y);
        decoded.y = uint16_t(rotation == LandscapeRotation::Deg270 ? kHeight - 1 - x : x);
    }
    return true;
}

// Record order may change as fingers lift. Retain each tracking ID's LVGL slot.
class TouchSlots {
public:
    std::array<TouchPoint, 2> Update(const TouchReport& report) {
        std::array<TouchPoint, 2> next{};
        std::array<bool, 2> used{};
        for (size_t slot = 0; slot < slots_.size(); ++slot)
            for (size_t i = 0; i < report.count; ++i)
                if (slots_[slot].pressed && slots_[slot].id == report.points[i].id) {
                    next[slot] = report.points[i];
                    used[i] = true;
                    break;
                }
        for (size_t i = 0; i < report.count; ++i) {
            if (used[i]) continue;
            for (auto& slot : next)
                if (!slot.pressed) { slot = report.points[i]; break; }
        }
        slots_ = next;
        return slots_;
    }
private:
    std::array<TouchPoint, 2> slots_{};
};
}

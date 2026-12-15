#pragma once
#include "doit_gamekit_2_config.h"
#include <pxa_board_common/rgb565_rotation.h>

namespace doit_gamekit_2 {
using pxa::board::LandscapeRotation;
constexpr auto kWireOrder = pxa::board::Rgb565WireOrder::LittleEndian;
using pxa::board::RotateRgb565;
using pxa::board::RotateRgb565Patch;
using pxa::board::RotateScaledRgb565;
using pxa::board::CaptureRotatedRgb565;

struct NativeWindow {
    int x = 0, y = 0, width = kNativeWidth, height = kNativeHeight;
    constexpr bool operator==(const NativeWindow&) const = default;
};

// The endpoints come from LVGL's rendered areas and are inclusive.
constexpr NativeWindow RotateWindow(int left, int top, int right, int bottom,
                                    LandscapeRotation rotation) {
    const int width = bottom - top + 1;
    const int height = right - left + 1;
    if (rotation == LandscapeRotation::Deg270)
        return {kHeight - 1 - bottom, left, width, height};
    return {top, kWidth - 1 - right, width, height};
}
}

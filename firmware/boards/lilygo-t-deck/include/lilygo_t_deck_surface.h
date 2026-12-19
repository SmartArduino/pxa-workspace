#pragma once
#include "lilygo_t_deck_config.h"
#include <algorithm>
#include <cstring>
#include <pxa/pxa_esp_surface.h>
#include <pxa_board_common/surface_rgb565.h>

namespace lilygo_t_deck {
// A direct frame must cover the display and leave every trusted overlay intact.
// Keep this decision independent of LVGL so the fallback can be tested on host.
inline bool CanPresentDirectly(const pxa_esp_surface_frame_t& frame,
                               bool composition_required, bool pointer_visible) {
    const auto visible = [](const pxa_esp_surface_ui_alpha_plane_t& plane) {
        return plane.visible && plane.opacity && plane.pixels && plane.alpha;
    };
    if (composition_required || pointer_visible || !frame.visible || (!frame.pixels && !frame.native_draw) ||
        frame.format != PXA_SURFACE_FORMAT_RGB565 ||
        !(frame.flags & PXA_SURFACE_FLAG_PREFER_DIRECT_SCANOUT) ||
        frame.x || frame.y || frame.opaque_ui_region_count ||
        visible(frame.ui_alpha_plane) || visible(frame.system_alpha_plane) ||
        (reinterpret_cast<uintptr_t>(frame.pixels) & 1) || (frame.stride_bytes & 1) ||
        frame.stride_bytes < frame.width * sizeof(uint16_t)) return false;
    for (const int scale : {1, 2, 4})
        if (frame.width * scale == kWidth && frame.height * scale == kHeight) return true;
    return false;
}

inline void Compose(const pxa_esp_surface_frame_t& frame, uint16_t* pixels,
                    int tile_x, int tile_y, int width, int height, size_t stride) {
    pxa::board::ComposeSurfaceRgb565(kWidth, kHeight, frame, pixels, tile_x, tile_y,
                                     width, height, stride);
}
}  // namespace lilygo_t_deck

// SPDX-License-Identifier: MIT
#include "lilygo_t_deck_rotation.h"
#include "lilygo_t_deck_surface.h"
#include <cassert>

using namespace lilygo_t_deck;

int main() {
    constexpr NativeWindow first{239, 0, 1, 1};
    static_assert(RotateWindow(0, 0, 0, 0, LandscapeRotation::Deg270) == first);
    static_assert(RotateWindow(0, 0, 319, 239, LandscapeRotation::Deg90) == NativeWindow{});
    alignas(4) uint16_t data[2]{0xf800, 0x07e0};
    pxa_esp_surface_frame_t frame{};
    frame.format = PXA_SURFACE_FORMAT_RGB565;
    frame.visible = 1;
    frame.flags = PXA_SURFACE_FLAG_PREFER_DIRECT_SCANOUT;
    frame.width = 160;
    frame.height = 120;
    frame.stride_bytes = 320;
    frame.pixels = reinterpret_cast<const uint8_t*>(data);
    assert(CanPresentDirectly(frame, false, false));
    assert(!CanPresentDirectly(frame, true, false));
    assert(!CanPresentDirectly(frame, false, true));
    uint16_t tile[5]{};
    Compose(frame, tile, 0, 0, 4, 1, 5);
    assert(tile[0] == 0xf800 && tile[1] == 0xf800 && tile[2] == 0x07e0 && !tile[4]);
    // Trusted opaque areas stay intact, with system alpha taking precedence.
    frame.opaque_ui_regions[0] = {0, 0, 1, 1};
    frame.opaque_ui_region_count = 1;
    assert(!CanPresentDirectly(frame, false, false));
    tile[0] = tile[1] = 42;
    const uint16_t system = 0x001f;
    const uint8_t alpha = 255;
    frame.system_alpha_plane = {&system, &alpha, 2, 1, 1, 0, 1, 1, 255, 1, 1};
    Compose(frame, tile, 0, 0, 4, 1, 5);
    assert(tile[0] == 42 && tile[1] == system && tile[2] == 0x07e0);
}

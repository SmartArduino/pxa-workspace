#include <pxa/pxa_esp_surface.h>
#include <pxa_board_common/surface_rgb565.h>

#include <cassert>
#include <cstdio>
#include <cstdlib>

namespace {

// Rounding may lose one step of a channel, but must never reach its neighbour.
void CheckChannel(int shift, int bits, uint32_t argb_shift) {
    const int max = (1 << bits) - 1;
    for (uint32_t alpha = 0; alpha < 256; ++alpha) {
        for (uint32_t color = 0; color <= alpha; ++color) {
            for (int background = 0; background <= max; ++background) {
                const auto output = pxa_esp_surface_blend_premultiplied_pixel(
                    uint16_t(background << shift), alpha << 24 | color << argb_shift);
                assert((output & ~(max << shift)) == 0);
                const double exact =
                    color * double(max) / 255 + background * double(255 - alpha) / 255;
                assert(std::abs((output >> shift) - exact) < 1.51);
            }
        }
    }
}

}  // namespace

int main() {
    CheckChannel(11, 5, 16);
    CheckChannel(5, 6, 8);
    CheckChannel(0, 5, 0);
    for (uint32_t alpha = 0; alpha < 256; ++alpha) {
        const auto white = pxa_esp_surface_blend_premultiplied_pixel(0xffff, alpha * 0x01010101u);
        assert((white >> 11) >= 30 && ((white >> 5) & 63) >= 62 && (white & 31) >= 30);
    }
    // Colors above their alpha are invalid input, but stay inside the channel.
    assert(pxa_esp_surface_blend_premultiplied_pixel(0xffff, 0x01ffffff) == 0xffff);

    // The same result through the compositor that the simple boards use.
    const uint32_t source[] = {0xf8f8f8f8, 0xc8c8c8c8, 0x80808080, 0};
    pxa_esp_surface_frame_t frame{};
    frame.visible = 1;
    frame.pixels = reinterpret_cast<const uint8_t*>(source);
    frame.width = 4;
    frame.height = 1;
    frame.stride_bytes = sizeof(source);
    frame.format = PXA_SURFACE_FORMAT_ARGB8888_PREMULTIPLIED;
    uint16_t pixels[] = {0xffff, 0xffff, 0xffff, 0x1234};
    pxa::board::ComposeSurfaceRgb565(4, 1, frame, pixels, 0, 0, 4, 1, 4);
    assert(pixels[0] == 0xffff && pixels[1] == 0xffff && pixels[2] == 0xffff);
    assert(pixels[3] == 0x1234);
    std::puts("Premultiplied ARGB over RGB565 passed");
}

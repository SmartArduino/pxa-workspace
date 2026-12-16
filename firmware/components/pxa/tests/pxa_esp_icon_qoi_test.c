#include "pxa_esp_icon_qoi.h"
#include <assert.h>
#include <stdio.h>

static void round_trip(unsigned side, unsigned kind) {
    unsigned stride = 4 * side + 8;
    uint8_t src[64 * 264] = {0}, dst[64 * 264], buf[64 * 64 * 5 + 22 + 8];
    uint32_t state = 17;
    for (unsigned y = 0; y < side; ++y)
        for (unsigned x = 0; x < side; ++x) {
            state = state * 1664525u + 1013904223u;
            uint32_t p = kind == 0   ? 0xff000000u
                         : kind == 1 ? 0x010101u * (x + y) + 0xff000000u
                         : kind == 2 ? ((x + y) % 3 == 0 ? 0u : 0x7fcea345u)
                                     : state;
            memcpy(src + y * stride + 4 * x, &p, 4);
        }
    size_t n = icon_qoi_encode(src, side, stride, buf, sizeof(buf));
    assert(n > 22 && !memcmp(buf, "qoif", 4));
    memset(dst, 0x37, sizeof(dst));
    assert(icon_qoi_decode(buf, n, dst, side, stride));
    for (unsigned y = 0; y < side; ++y) {
        assert(!memcmp(src + y * stride, dst + y * stride, 4 * side));
        assert(dst[y * stride + 4 * side] == 0x37);
    }
    assert(!icon_qoi_encode(src, side, stride, buf, 22));
    assert(!icon_qoi_decode(buf, n - 1, dst, side, stride));
    assert(!icon_qoi_decode(buf, n, dst, side, 4 * side - 1));
    assert(!icon_qoi_decode(buf, n, dst, side + 1, stride));
    buf[n - 1] = 0;
    assert(!icon_qoi_decode(buf, n, dst, side, stride));
}
int main(void) {
    for (unsigned kind = 0; kind < 4; ++kind) {
        round_trip(1, kind);
        round_trip(42, kind);
        round_trip(64, kind);
    }
    uint8_t run[] = {'q', 'o', 'i', 'f', 0, 0, 0, 1, 0, 0, 0, 1, 4, 0, 0xc1, 0, 0, 0, 0, 0, 0, 0, 1},
            dst[4];
    assert(!icon_qoi_decode(run, sizeof(run), dst, 1, 4));
    run[14] = 0xff;
    assert(!icon_qoi_decode(run, sizeof(run), dst, 1, 4));
    run[14] = 0xc0;
    assert(icon_qoi_decode(run, sizeof(run), dst, 1, 4));
    assert(!memcmp(dst, (uint8_t[]){0, 0, 0, 255}, 4));
    puts("Launcher QOI: BGRA, alpha, run lengths, padding, dimensions and truncation passed");
}

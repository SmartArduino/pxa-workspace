#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>

/* Small square launcher rasters. LVGL ARGB8888 is BGRA in memory on ESP.
 * The file payload follows the QOI 1.0 RGBA stream specification. */
typedef struct {
    uint8_t b, g, r, a;
} icon_pixel_t;
static inline unsigned icon_index(icon_pixel_t p) {
    return (3u * p.r + 5u * p.g + 7u * p.b + 11u * p.a) & 63u;
}
static const uint8_t icon_end[8] = {0, 0, 0, 0, 0, 0, 0, 1};
static inline size_t icon_qoi_encode(const uint8_t *pixels, size_t side, size_t stride, uint8_t *out,
                                     size_t capacity) {
    if (!side || side > 64 || stride < 4 * side || capacity < 22) return 0;
    const uint8_t header[14] = {'q', 'o', 'i', 'f',           0, 0, 0, (uint8_t)side,
                                0,   0,   0,   (uint8_t)side, 4, 0};
    memcpy(out, header, sizeof(header));
    size_t n = 14, run = 0;
    icon_pixel_t prev = {0, 0, 0, 255}, index[64] = {{0}};
    for (size_t i = 0; i < side * side; ++i) {
        icon_pixel_t px;
        memcpy(&px, pixels + (i / side) * stride + (i % side) * 4, 4);
        if (n + 6 + sizeof(icon_end) > capacity) return 0;
        if (!memcmp(&px, &prev, 4)) {
            if (++run == 62 || i + 1 == side * side) {
                out[n++] = (uint8_t)(0xc0 | (run - 1));
                run = 0;
            }
            continue;
        }
        if (run) {
            out[n++] = (uint8_t)(0xc0 | (run - 1));
            run = 0;
        }
        unsigned slot = icon_index(px);
        if (!memcmp(&px, &index[slot], 4))
            out[n++] = (uint8_t)slot;
        else {
            index[slot] = px;
            int dr = px.r - prev.r, dg = px.g - prev.g, db = px.b - prev.b;
            int rg = dr - dg, bg = db - dg;
            if (px.a != prev.a) {
                out[n++] = 0xff;
                out[n++] = px.r;
                out[n++] = px.g;
                out[n++] = px.b;
                out[n++] = px.a;
            } else if (dr >= -2 && dr <= 1 && dg >= -2 && dg <= 1 && db >= -2 && db <= 1) {
                out[n++] = (uint8_t)(0x40 | ((dr + 2) << 4) | ((dg + 2) << 2) | (db + 2));
            } else if (dg >= -32 && dg <= 31 && rg >= -8 && rg <= 7 && bg >= -8 && bg <= 7) {
                out[n++] = (uint8_t)(0x80 | (dg + 32));
                out[n++] = (uint8_t)(((rg + 8) << 4) | (bg + 8));
            } else {
                out[n++] = 0xfe;
                out[n++] = px.r;
                out[n++] = px.g;
                out[n++] = px.b;
            }
        }
        prev = px;
    }
    memcpy(out + n, icon_end, sizeof(icon_end));
    return n + sizeof(icon_end);
}
static inline bool icon_qoi_decode(const uint8_t *data, size_t bytes, uint8_t *pixels, size_t side,
                                   size_t stride) {
    if (!side || side > 64 || stride < 4 * side || bytes < 23) return false;
    const uint8_t header[14] = {'q', 'o', 'i', 'f',           0, 0, 0, (uint8_t)side,
                                0,   0,   0,   (uint8_t)side, 4, 0};
    if (memcmp(data, header, 14) || memcmp(data + bytes - 8, icon_end, 8)) return false;
    const size_t end = bytes - 8;
    icon_pixel_t px = {0, 0, 0, 255}, index[64] = {{0}};
    size_t n = 14, run = 0;
    for (size_t i = 0; i < side * side; ++i) {
        if (run)
            --run;
        else {
            if (n == end) return false;
            const uint8_t op = data[n++];
            if (op >= 0xfe) {
                if (end - n < (op == 0xff ? 4u : 3u)) return false;
                px.r = data[n++];
                px.g = data[n++];
                px.b = data[n++];
                if (op == 0xff) px.a = data[n++];
            } else if (op < 0x40)
                px = index[op];
            else if (op < 0x80) {
                px.r += ((op >> 4) & 3) - 2;
                px.g += ((op >> 2) & 3) - 2;
                px.b += (op & 3) - 2;
            } else if (op < 0xc0) {
                if (n == end) return false;
                int dg = (op & 63) - 32, delta = data[n++];
                px.r += dg + (delta >> 4) - 8;
                px.g += dg;
                px.b += dg + (delta & 15) - 8;
            } else
                run = op & 63;
            index[icon_index(px)] = px;
        }
        memcpy(pixels + (i / side) * stride + 4 * (i % side), &px, 4);
    }
    return n == end && !run;
}

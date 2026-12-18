#pragma once

#include "pxa/image/codecs.h"
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

/* Decode with the existing streaming PNG backend. No LVGL allocator, global
 * image cache or dispatcher may be touched from the reader task. */
static void *launcher_allocate(void *context, size_t size) {
    (void)context;
    return heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}
static void launcher_free(void *context, void *data) {
    (void)context;
    heap_caps_free(data);
}

/* Aspect-fit a straight-alpha BGRA image. Alpha-weighted box filtering
 * keeps invisible RGB outside the silhouette from bleeding into the edges. */
static void launcher_fit(const pxa_asset_object_view_t *src, uint8_t *dst, unsigned side) {
    const unsigned w = src->width, h = src->height, span = w > h ? w : h;
    unsigned ow = (w * side + span / 2) / span, oh = (h * side + span / 2) / span;
    if (!ow) ow = 1;
    if (!oh) oh = 1;
    memset(dst, 0, side * side * 4);
    for (unsigned y = 0; y < oh; ++y) {
        unsigned y0 = y * h / oh, y1 = (y + 1) * h / oh;
        if (y1 == y0) ++y1;
        for (unsigned x = 0; x < ow; ++x) {
            unsigned x0 = x * w / ow, x1 = (x + 1) * w / ow;
            if (x1 == x0) ++x1;
            uint32_t alpha = 0, sum[3] = {0};
            for (unsigned j = y0; j < y1; ++j) {
                const uint8_t *p = src->data + (j * w + x0) * 4;
                for (unsigned i = x0; i < x1; ++i, p += 4) {
                    alpha += p[3];
                    for (int c = 0; c < 3; ++c) sum[c] += p[c] * p[3];
                }
            }
            if (alpha) {
                uint8_t *out = dst + ((y + (side - oh) / 2) * side + x + (side - ow) / 2) * 4;
                for (int c = 0; c < 3; ++c) out[c] = (sum[c] + alpha / 2) / alpha;
                unsigned samples = (x1 - x0) * (y1 - y0);
                out[3] = (alpha + samples / 2) / samples;
            }
        }
    }
}

static bool launcher_png(const char *path, uint8_t *dst, unsigned side) {
    if (!side || side > 64) return false;
    struct stat st;
    FILE *file = fopen(path, "rb");
    if (!file) return false;
    bool ok = false;
    pxa_memory_budget_t *budget = NULL;
    pxa_image_decoder_t *decoder = NULL;
    pxa_decoded_image_t image = {0};
    uint8_t buffer[1024];
    if (fstat(fileno(file), &st) || !S_ISREG(st.st_mode) || st.st_size < 24 ||
        st.st_size > PXA_ESP_PACKAGE_MAX_ICON_BYTES) goto done;
    const size_t total = (size_t)st.st_size;
    size_t n = fread(buffer, 1, sizeof(buffer), file);
    if (n < 24 || memcmp(buffer + 12, "IHDR", 4) ||
        read_big_endian_u32(buffer + 16) > PXA_ESP_PACKAGE_MAX_ICON_DIMENSION ||
        read_big_endian_u32(buffer + 20) > PXA_ESP_PACKAGE_MAX_ICON_DIMENSION) goto done;
    const pxa_memory_budget_config_t config = {.limit = {0, 448 * 1024},
                                               .temporary_limit = {0, 160 * 1024}};
    pxa_memory_owner_t owner;
    budget = launcher_allocate(NULL, sizeof(*budget));
    if (!budget || pxa_memory_budget_init(budget, &config) ||
        pxa_memory_owner_open(budget, config.limit, &owner)) goto done;
    pxa_memory_allocator_t pixels = {budget, owner, 1, PXA_MEMORY_IMAGE, NULL,
                                     launcher_allocate, launcher_free};
    pxa_memory_allocator_t scratch = pixels;
    scratch.kind = PXA_MEMORY_TEMPORARY;
    const pxa_image_codec_t *const codecs[] = {&pxa_stream_png_codec};
    const pxa_image_backend_t backend = {codecs, 1};
    const pxa_image_decode_options_t options = {.max_width = 256, .max_height = 256,
        .max_pixels = 65536, .max_encoded_bytes = PXA_ESP_PACKAGE_MAX_ICON_BYTES, .formats = 1};
    pxa_status_t status = pxa_image_decoder_create(&options, &pixels, &scratch, &backend, &decoder);
    size_t received = 0;
    while (!status && n) {
        status = pxa_image_decoder_write(decoder, (pxa_bytes_t){buffer, n});
        received += n;
        n = fread(buffer, 1, sizeof(buffer), file);
    }
    if (!status && !ferror(file) && received == total && !pxa_image_decoder_finish(decoder, &image)) {
        pxa_asset_object_view_t view;
        pxa_asset_object_view(image.image, &view);
        if (view.encoding == PXA_ASSET_ENCODING_BGRA8888 && view.width && view.height &&
            view.bytes == (uint32_t)view.width * view.height * 4) {
            launcher_fit(&view, dst, side);
            ok = true;
        }
    }
    pxa_image_decoder_destroy(decoder);
    pxa_asset_object_release(image.image);
    (void)pxa_memory_owner_close(budget, owner);
done:
    heap_caps_free(budget);
    fclose(file);
    return ok;
}

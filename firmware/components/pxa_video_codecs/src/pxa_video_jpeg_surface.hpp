// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "pxa_video_surface_draw.hpp"
#include "pxa/resource_budget.h"
#include <atomic>
#include <new>

namespace pxa_video::jpeg_surface {
struct alignas(128) Picture {
    std::atomic<unsigned> refs{1};
    void *storage = nullptr;
    size_t capacity = 0;
    uint16_t width = 0, height = 0;

    uint16_t *pixels() { return reinterpret_cast<uint16_t *>(this + 1); }
    const uint16_t *pixels() const { return reinterpret_cast<const uint16_t *>(this + 1); }

    static Picture *allocate(const pxa_memory_allocator_t *allocator, size_t bytes) {
        void *raw = pxa_memory_allocate(allocator, sizeof(Picture) + bytes + 127);
        if (!raw) return nullptr;
        auto *picture = new(reinterpret_cast<void *>((uintptr_t(raw) + 127) & ~uintptr_t(127))) Picture;
        picture->storage = raw;
        picture->capacity = bytes;
        return picture;
    }

    static void release(const void *retained) {
        if (!retained) return;
        auto *picture = const_cast<Picture *>(static_cast<const Picture *>(retained));
        if (picture->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            void *storage = picture->storage;
            picture->~Picture();
            pxa_memory_release(storage);
        }
    }
};

struct Frame {
    const Picture *picture;
    native_surface::Rect region;
    uint16_t logical_width, logical_height;
    unsigned step;
};

inline bool draw(const void *payload, const pxa_esp_surface_native_target_t *target) {
    const auto &f = *static_cast<const Frame *>(payload);
    using namespace native_surface;
    if (!valid_target(*target, f.logical_width, f.logical_height)) return false;
    const auto r = rotate_rect(f.region, f.logical_width, f.logical_height, target->rotation);
    const auto &p = *f.picture;
    ppa_srm_oper_config_t op{};
    op.in.buffer = p.pixels();
    op.in.pic_w = op.in.block_w = p.width;
    op.in.pic_h = op.in.block_h = p.height;
    op.in.srm_cm = PPA_SRM_COLOR_MODE_RGB565;
    op.out.buffer = target->pixels;
    op.out.buffer_size = target->size;
    op.out.pic_w = target->stride_bytes / 2;
    op.out.pic_h = target->height;
    op.out.block_offset_x = r.x;
    op.out.block_offset_y = r.y;
    op.out.srm_cm = PPA_SRM_COLOR_MODE_RGB565;
    op.rotation_angle = angles[target->rotation];
    op.scale_x = op.scale_y = f.step / 16.0f;
    op.mode = PPA_TRANS_MODE_BLOCKING;
    const auto client = scaler();
    if (!client || ppa_do_scale_rotate_mirror(client, &op) != ESP_OK) {
        if (target->rotation) return false;
        const auto stride = target->stride_bytes / 2;
        for (unsigned y = 0; y < r.h; ++y) {
            auto *dst = target->pixels + size_t(r.y + y) * stride + r.x;
            const auto *src = p.pixels() + size_t(y * p.height / r.h) * p.width;
            for (unsigned x = 0; x < r.w; ++x) dst[x] = src[x * p.width / r.w];
        }
    }
    clear_borders(*target, r);
    return true;
}

inline bool stage(Picture &picture, uint8_t *base, uint32_t stride, uint16_t rows,
                  unsigned x, unsigned y, unsigned width, unsigned height) {
    const auto step = native_surface::exact_step(picture.width, picture.height, width, height);
    if (!step || !native_surface::scaler()) return false;
    void *payload = nullptr;
    picture.refs.fetch_add(1, std::memory_order_relaxed);
    if (!pxa_esp_surface_stage_native_reference(base, sizeof(Frame), draw, &picture,
                                                Picture::release, &payload)) {
        Picture::release(&picture);
        return false;
    }
    new(payload) Frame{&picture, {x,y,width,height}, uint16_t(stride/2), rows, step};
    return true;
}
}

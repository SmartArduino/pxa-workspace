// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <algorithm>
#include "driver/ppa.h"
#include "pxa/pxa_esp_surface.h"

namespace pxa_video::native_surface {
struct Rect { unsigned x, y, w, h; };
inline ppa_client_handle_t scaler() {
    // One Host client serves all display leases, including a paused picture
    // that outlives the decoder. The renderer holds only one Surface lease.
    static const ppa_client_handle_t client = [] {
        ppa_client_config_t config{};
        config.oper_type = PPA_OPERATION_SRM;
        config.max_pending_trans_num = 1;
        config.data_burst_length = PPA_DATA_BURST_LENGTH_128;
        ppa_client_handle_t value = nullptr;
        return ppa_register_client(&config, &value) == ESP_OK ? value : nullptr;
    }();
    return client;
}

inline Rect rotate_rect(const Rect &r, unsigned width, unsigned height, uint8_t rotation) {
    switch (rotation) {
        case 1: return {height-r.y-r.h, r.x, r.h, r.w};
        case 2: return {width-r.x-r.w, height-r.y-r.h, r.w, r.h};
        case 3: return {r.y, width-r.x-r.w, r.h, r.w};
        default: return r;
    }
}

inline void clear_borders(const pxa_esp_surface_native_target_t &target, const Rect &r) {
    // PPA invalidates output cache lines before DMA. Paint the bars afterwards
    // so the engine cannot discard border pixels that share a cache line.
    const unsigned stride = target.stride_bytes / sizeof(uint16_t);
    uint16_t *row = target.pixels;
    for (unsigned y=0; y<r.y; ++y, row+=stride) std::fill_n(row, target.width, 0);
    const unsigned right = r.x + r.w;
    if (r.x || right < target.width) {
        for (unsigned y=0; y<r.h; ++y, row+=stride) {
            std::fill_n(row, r.x, 0);
            std::fill_n(row+right, target.width-right, 0);
        }
    } else row += size_t(r.h)*stride;
    for (unsigned y=r.y+r.h; y<target.height; ++y, row+=stride) std::fill_n(row, target.width, 0);
}

inline bool valid_target(const pxa_esp_surface_native_target_t &target,
                         unsigned logical_w, unsigned logical_h) {
    const bool quarter_turn = target.rotation & 1;
    const unsigned width = quarter_turn ? logical_h : logical_w;
    const unsigned height = quarter_turn ? logical_w : logical_h;
    return target.pixels && target.rotation <= 3 && target.width == width &&
        target.height == height && !(target.stride_bytes & 1) &&
        target.stride_bytes >= width*2 &&
        target.size >= size_t(target.stride_bytes)*(height-1)+width*2;
}

inline constexpr ppa_srm_rotation_angle_t angles[] = {PPA_SRM_ROTATION_ANGLE_0,
    PPA_SRM_ROTATION_ANGLE_270,PPA_SRM_ROTATION_ANGLE_180,PPA_SRM_ROTATION_ANGLE_90};

inline unsigned scale_step(unsigned sw, unsigned sh, unsigned dw, unsigned dh) {
    return std::min({dw*16/sw, dh*16/sh, 255u});
}

inline unsigned exact_step(unsigned sw, unsigned sh, unsigned dw, unsigned dh) {
    const unsigned step = std::max((dw*16+sw-1)/sw, (dh*16+sh-1)/sh);
    return step && step < 256 && sw*step/16 == dw && sh*step/16 == dh ? step : 0;
}
}

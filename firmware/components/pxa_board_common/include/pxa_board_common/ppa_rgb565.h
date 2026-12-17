// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstdint>
#include <driver/ppa.h>
#if CONFIG_IDF_TARGET_ESP32S31 && CONFIG_SPIRAM
#include <esp_cache.h>
#include <esp_memory_utils.h>
#include <soc/soc.h>
#endif

namespace pxa::board {
// The caller owns both buffers until the blocking SRM transaction completes.
// Stride is in pixels. The output occupies a complete, cache-aligned buffer.
inline esp_err_t RotatePpaRgb565(ppa_client_handle_t client, const uint16_t* source,
                                 uint32_t stride, uint32_t width, uint32_t height,
                                 uint16_t* output, ppa_srm_rotation_angle_t angle,
                                 bool swap_bytes) {
#if CONFIG_IDF_TARGET_ESP32S31 && CONFIG_SPIRAM
    // IDF's PPA driver only writes back sources inside the boot PSRAM heap.
    // A Guest buffer can also live in a cached, dynamically mapped MMU window.
    // Publish the last CPU writes (including the overlay) before PPA reads it.
    const auto address = reinterpret_cast<uintptr_t>(source);
    if (address >= SOC_EXTRAM_LOW && address < SOC_EXTRAM_HIGH && !esp_ptr_external_ram(source)) {
        const uint64_t bytes = uint64_t(stride) * height * sizeof(*source);
        if (!bytes || bytes > SOC_EXTRAM_HIGH - address) return ESP_ERR_INVALID_ARG;
        const auto status = esp_cache_msync(const_cast<uint16_t*>(source), size_t(bytes),
            ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_UNALIGNED);
        if (status != ESP_OK) return status;
    }
#endif
    const bool quarter_turn = angle == PPA_SRM_ROTATION_ANGLE_90 || angle == PPA_SRM_ROTATION_ANGLE_270;
    ppa_srm_oper_config_t operation{};
    operation.in.buffer = source;
    operation.in.pic_w = stride;
    operation.in.block_w = width;
    operation.in.pic_h = operation.in.block_h = height;
    operation.in.srm_cm = PPA_SRM_COLOR_MODE_RGB565;
    operation.out.buffer = output;
    operation.out.buffer_size = width * height * sizeof(uint16_t);
    operation.out.pic_w = quarter_turn ? height : width;
    operation.out.pic_h = quarter_turn ? width : height;
    operation.out.srm_cm = PPA_SRM_COLOR_MODE_RGB565;
    operation.rotation_angle = angle;
    operation.scale_x = operation.scale_y = 1.0f;
    operation.byte_swap = swap_bytes;
    operation.alpha_update_mode = PPA_ALPHA_NO_CHANGE;
    operation.mode = PPA_TRANS_MODE_BLOCKING;
    return ppa_do_scale_rotate_mirror(client, &operation);
}
}

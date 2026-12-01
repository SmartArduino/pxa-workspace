// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <pxa/pxa_peripherals.h>
#include <pxa_ext/vision_frame.h>
// A board-owned camera, accessed only from the worker after exact-scope
// foreground permission. prepare/read/finish may block for a bounded driver
// deadline; Host callbacks never perform driver I/O. finish must release all
// session state even after a failed prepare/read. One physical session only.
struct PxaBoardVisionDriver {
    void* context;
    bool jpeg, inference;
    pxa_status_t (*prepare)(void*, uint16_t format);
    pxa_status_t (*read)(void*, uint8_t*, size_t capacity, size_t* size);
    void (*finish)(void*);
    const pxa_camera_profile_t* profiles = nullptr;
    size_t profile_count = 0;
    pxa_status_t (*prepare_profile)(void*, const pxa_camera_profile_t&) = nullptr;
    // Optional worker-only preview producer. Its immutable, budgeted result
    // is published as a Core IMAGE. Such drivers capture only on demand.
    pxa_status_t (*preview)(void*, pxa_raster_asset_t**) = nullptr;
    // JPEG-only cameras can decode the already captured bytes on this worker.
    pxa_status_t (*preview_jpeg)(void*, const uint8_t*, size_t, pxa_raster_asset_t**) = nullptr;
    // Optional continuous H.264 producer. A first stream read starts it, and
    // closing the port stops it. Writes into a free aligned slot and may
    // return an independent immutable preview for the same capture.
    pxa_status_t (*capture_video)(void*, uint8_t*, size_t, size_t*, uint64_t* capture_us,
        pxa_raster_asset_t** preview) = nullptr;
};
bool pxa_board_vision_port_initialize(const PxaBoardVisionDriver*);

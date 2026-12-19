// SPDX-License-Identifier: Apache-2.0
#include "board.h"
#include "espp4_a_images.h"
#include <algorithm>
#include <cinttypes>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>

namespace espp4_a {

void Board::LogStatistics() {
    portENTER_CRITICAL(&scan_lock_);
    const auto stats = scan_clock_.TakeStats();
#if CONFIG_ESP32P4_REV_MIN_FULL >= 300
    const auto vsync = vsync_timing_.TakeStats();
#endif
    portEXIT_CRITICAL(&scan_lock_);
    ESP_LOGI(kTag, "Scanout: scans=%" PRIu32 " delayed=%" PRIu32 " max_gap_us=%" PRIu32
        " surface_misses=%u surface_holds=%u ui_stack_free=%u raster_stack_free=%u",
        stats.scans, stats.delayed, stats.max_interval_us, missed_surfaces_, held_surfaces_,
        unsigned(uxTaskGetStackHighWaterMark(nullptr)),
        raster_task_ ? unsigned(uxTaskGetStackHighWaterMark(raster_task_)) : 0u);
    missed_surfaces_ = held_surfaces_ = 0;
#if CONFIG_ESP32P4_REV_MIN_FULL >= 300
    ESP_LOGI(kTag, "DSI VSYNC: pulses=%" PRIu32 " delayed=%" PRIu32 " max_gap_us=%" PRIu32,
        vsync.scans, vsync.delayed, vsync.max_interval_us);
#endif
    const auto rotations = rotation_engine_.TakeStats();
    ESP_LOGI(kTag, "Display stages: paint=%llu acquire=%llu compose=%llu rotate=%llu submit=%llu scan_wait=%llu us direct=%lu",
        static_cast<unsigned long long>(painted_frames_ ? paint_us_ / painted_frames_ : 0),
        static_cast<unsigned long long>(composed_frames_ ? acquire_us_ / composed_frames_ : 0),
        static_cast<unsigned long long>(composed_frames_ ? compose_us_ / composed_frames_ : 0),
        static_cast<unsigned long long>(rotated_frames_ ? rotation_us_ / rotated_frames_ : 0),
        static_cast<unsigned long long>((composed_frames_ + ui_native_frames_) ? submit_us_ / (composed_frames_ + ui_native_frames_) : 0),
        static_cast<unsigned long long>((composed_frames_ + ui_native_frames_) ? scan_wait_us_ / (composed_frames_ + ui_native_frames_) : 0),
        static_cast<unsigned long>(direct_frames_));
    ESP_LOGI(kTag, "Opaque fallback counts: acquire=%lu coverage=%lu alpha_deferred=%lu",
        static_cast<unsigned long>(direct_acquire_misses_), static_cast<unsigned long>(direct_coverage_misses_),
        static_cast<unsigned long>(alpha_deferred_));
    ESP_LOGI(kTag, "UI work: passes=%lu input_total_us=%llu lvgl_total_us=%llu lvgl_max_us=%lu native_direct=%lu backdrop_direct=%lu native_blits=%lu",
        (unsigned long)ui_passes_, (unsigned long long)input_poll_us_,
        (unsigned long long)lvgl_timer_us_, (unsigned long)lvgl_timer_max_us_,
        (unsigned long)direct_native_frames_, (unsigned long)direct_backdrop_frames_, (unsigned long)native_blits_);
    ESP_LOGI(kTag, "Touch work: irq=%lu reads=%lu errors=%lu",
        (unsigned long)touch_irq_count_.exchange(0), (unsigned long)touch_reads_, (unsigned long)touch_errors_);
    ESP_LOGI(kTag, "Native UI: direct=%u frames=%lu damage_pixels=%llu",
        unsigned(ui_render_.direct()), (unsigned long)ui_native_frames_,
        (unsigned long long)ui_damage_pixels_);
    ESP_LOGI(kTag, "Compose: frames=%lu mean_us=%llu rotation_mean_us=%llu ppa=%lu software=%lu masks=%u guest_plane=%u system_plane=%u",
        static_cast<unsigned long>(composed_frames_),
        static_cast<unsigned long long>(composed_frames_ ? compose_us_ / composed_frames_ : 0),
        static_cast<unsigned long long>(rotated_frames_ ? rotation_us_ / rotated_frames_ : 0),
        static_cast<unsigned long>(rotations.hardware), static_cast<unsigned long>(rotations.software),
        unsigned(compose_masks_), unsigned(compose_guest_plane_), unsigned(compose_system_plane_));
    compose_us_ = rotation_us_ = 0; composed_frames_ = rotated_frames_ = 0;
    acquire_us_ = submit_us_ = scan_wait_us_ = paint_us_ = 0; painted_frames_ = 0;
    direct_frames_ = 0;
    direct_native_frames_ = direct_backdrop_frames_ = native_blits_ = 0;
    input_poll_us_ = lvgl_timer_us_ = 0; ui_passes_ = lvgl_timer_max_us_ = 0;
    touch_reads_ = touch_errors_ = 0;
    direct_acquire_misses_ = direct_coverage_misses_ = 0;
    alpha_deferred_ = 0;
    ui_damage_pixels_ = 0; ui_native_frames_ = 0;
}

bool Board::Capture(uint16_t* pixels, size_t count, bool after, pxadb::TestControlCaptureInfo* info) {
    if (!pixels || count < FramePixels()) return false;
    if (!Lock(1500)) {
        ESP_LOGW(kTag, "Timed out waiting for the display lock during capture");
        return false;
    }
    lv_lock();
    if (after) {
        capture_refresh_ = true;
        lv_obj_invalidate(lv_display_get_screen_active(display_)); lv_refr_now(display_);
        capture_refresh_ = false;
    }
    // No LVGL rendering can run under this lock. Finish pending scans before
    // copying, including ordinary captures whose previous front was reused.
    CollectCompletions();
    while (pending_count_) { WaitScan(); CollectCompletions(); }
    if (frame_valid_) {
        const uint8_t rotation = rotation_;
        const uint32_t width = LogicalWidth(), height = LogicalHeight();
        CopyLogicalFrame(frames_[front_], pixels, Width(), Height(), rotation);
        if (info) {
            info->width = width; info->height = height; info->stride_bytes = width * 2;
            info->frame_id = completed_; info->completed_timestamp_us = completed_us_;
            info->source = panel_profile_->capture_source;
        }
    }
    const bool ready = frame_valid_;
    lv_unlock(); Unlock(); return ready;
}

bool Board::Diagnostics() {
    // The desktop is already scanned out. Keep the internal runtime stack
    // reservation until the radio's boot allocations have had their turn.
    if (radio_deadline_us_ != 0) (void)WaitForRadio();
    pxadb::TestControlAdapter adapter;
    adapter.context = this; adapter.width = Width(); adapter.height = Height();
    adapter.max_pointers = espp4_a::kTouchPointers;
    adapter.display_size = [](void* c, uint16_t* w, uint16_t* h) {
        static_cast<Board*>(c)->DisplaySize(w, h);
    };
    if constexpr (Carrier::kHasGamepad) {
        adapter.physical_input_state = [](void* c, pxadb::TestControlInputState* state) {
            auto* b = static_cast<Board*>(c);
            if (!state || !b->Lock(1000)) return false;
            state->physical_buttons = b->carrier_.Buttons();
            state->physical_active = state->physical_buttons || b->pressed_ || b->button_down_;
            b->Unlock();
            return true;
        };
    }
    adapter.route_pointer_down = [](void* c) {
        auto* b = static_cast<Board*>(c);
        if (!b->Lock(1000)) return false;
        lv_lock(); const bool accepted = !b->PhysicalPointerBlocked() && !b->Wake(); lv_unlock(); b->Unlock(); return accepted;
    };
    adapter.inject_pointer = [](void* c, uint8_t id, uint16_t x, uint16_t y, bool down) {
        auto* b = static_cast<Board*>(c);
        if (id >= espp4_a::kTouchPointers || !b->Lock(1000)) return false;
        if (x >= b->LogicalWidth() || y >= b->LogicalHeight()) { b->Unlock(); return false; }
        const bool accepted = !b->PhysicalPointerBlocked() && b->samples_.Push(id, x, y, down);
        b->Unlock(); return accepted;
    };
    adapter.cancel_pointer = [](void* c, uint8_t id) {
        auto* b = static_cast<Board*>(c);
        if (!b->Lock(1000)) return false;
        const bool ok = b->samples_.Cancel(id); b->Unlock(); return ok;
    };
    adapter.route_key = [](void* c, pxadb::TestControlKey key) {
        auto* b = static_cast<Board*>(c);
        if (!b->Lock(1000)) return false;
        lv_lock(); b->Key(key); lv_unlock(); b->Unlock(); return true;
    };
    adapter.capture_rgb565 = [](void* c, uint16_t* p, size_t n, bool after, pxadb::TestControlCaptureInfo* info) {
        return static_cast<Board*>(c)->Capture(p, n, after, info);
    };
    adapter.try_encode_jpeg = [](void*, const uint16_t* pixels, const pxadb::TestControlCaptureInfo& info,
                                 uint8_t quality, size_t* size) {
        return TryEncodeScreenshot(pixels, info.width, info.height, quality, size);
    };
    adapter.set_input_takeover_callback = [](void* c, pxadb::TestControlTakeoverCallback cb, void* ctx) {
        auto* b = static_cast<Board*>(c);
        if (!b->Lock(1000)) return;
        b->takeover_ = cb; b->takeover_context_ = ctx; b->Unlock();
    };
    adapter.presentation_fps_x10 = [](void*) { return pxa_board_performance_refresh(); };
    const auto result = pxadb::ConfigureTestControl(&adapter);
    if (runtime_stack_reserve_) {
#if CONFIG_PXADB_ENABLED
        // Complete diagnostics allocations while the runtime block is pinned.
        // The integration's following Start() call is idempotent.
        if (pxa_board_performance_get(PXSYS_REFERENCE_PXADB)) (void)pxadb::Start();
#endif
        heap_caps_free(runtime_stack_reserve_);
        runtime_stack_reserve_ = nullptr;
        ESP_LOGI(kTag, "Runtime stack handoff: largest_sram=%u",
            unsigned(heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)));
    }
    return result == ESP_OK || result == ESP_ERR_NOT_SUPPORTED;
}

}  // namespace espp4_a

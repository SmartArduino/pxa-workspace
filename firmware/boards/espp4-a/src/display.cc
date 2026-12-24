// SPDX-License-Identifier: Apache-2.0
#include "board.h"
#include "espp4_a_images.h"
#include "espp4_a_pixels.h"
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <driver/ledc.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>

namespace espp4_a {

#ifdef PXA_ESPP4_ROTATION_SELFTEST
bool VerifyHardwareRotation(RotationEngine&, uint16_t*, uint16_t*, uint32_t, uint32_t);
#endif

bool Board::InitializeDisplay() {
    mutex_ = xSemaphoreCreateRecursiveMutex();
    // The DMA ISR must access this queue while Flash/PSRAM caches are disabled.
    frame_done_ = xSemaphoreCreateCountingStatic(3, 0, &frame_done_storage_);
    if (!mutex_ || !frame_done_) return false;
    const ledc_timer_config_t timer = {.speed_mode = LEDC_LOW_SPEED_MODE,
        .duty_resolution = LEDC_TIMER_10_BIT, .timer_num = LEDC_TIMER_0,
        .freq_hz = 20000, .clk_cfg = LEDC_AUTO_CLK};
    const ledc_channel_config_t channel = {.gpio_num = PXA_ESPP4_BACKLIGHT_GPIO, .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel = LEDC_CHANNEL_0, .timer_sel = LEDC_TIMER_0, .duty = 0};
    if (ledc_timer_config(&timer) != ESP_OK || ledc_channel_config(&channel) != ESP_OK) return false;
    light_.Configure(LEDC_CHANNEL_0, 1023, Carrier::kBrightness);
    espp4_a_touch_id_fn probe = nullptr;
    if constexpr (Carrier::kDetectPanel)
        probe = [](void* context) { return static_cast<Board*>(context)->ProbeRxId(); };
    if (espp4_a_panel_create(probe, this, &panel_profile_, &panel_) != ESP_OK ||
        esp_lcd_dpi_panel_get_frame_buffer(panel_, 2,
            reinterpret_cast<void**>(&frames_[0]), reinterpret_cast<void**>(&frames_[1])) != ESP_OK) return false;
    const esp_lcd_dpi_panel_event_callbacks_t callbacks = {
        .on_frame_buf_complete = FrameComplete,
#if CONFIG_ESP32P4_REV_MIN_FULL >= 300
        .on_vsync = Vsync,
#endif
    };
    if (esp_lcd_dpi_panel_register_event_callbacks(panel_, &callbacks, this) != ESP_OK ||
        esp_lcd_panel_init(panel_) != ESP_OK) return false;
    lv_init();
    espp4_a_init_frame_copy();
#if PXA_ESPP4_PIXEL_SELFTEST
    if (!espp4_a_pixels_device_test()) return false;
#endif
    lv_tick_set_cb([]() -> uint32_t { return esp_timer_get_time() / 1000; });
    display_ = lv_display_create(Width(), Height());
    if (!display_) return false;
    lv_display_set_color_format(display_, LV_COLOR_FORMAT_RGB565);
    lv_display_set_user_data(display_, this);
    lv_display_add_event_cb(display_, [](lv_event_t* event) {
        // Public invalidation notifications cover dialogs, status changes,
        // animations and app transitions, including changes before a flush.
        auto* board = static_cast<Board*>(lv_event_get_user_data(event));
        ++board->lvgl_revision_;
        const lv_area_t overlay = {
            (board->Width() - PXA_BOARD_PERFORMANCE_OVERLAY_WIDTH) / 2, 0,
            (board->Width() + PXA_BOARD_PERFORMANCE_OVERLAY_WIDTH) / 2 - 1,
            PXA_BOARD_PERFORMANCE_OVERLAY_HEIGHT - 1};
        board->ui_render_.IncludeOverlay(static_cast<lv_area_t*>(lv_event_get_param(event)),
            pxa_board_performance_get(PXSYS_REFERENCE_PERFORMANCE_OVERLAY), overlay);
    }, LV_EVENT_INVALIDATE_AREA, this);
    lv_display_add_event_cb(display_, [](lv_event_t* event) {
        static_cast<Board*>(lv_event_get_user_data(event))->paint_started_us_ = esp_timer_get_time();
    }, LV_EVENT_RENDER_START, this);
    lv_display_add_event_cb(display_, [](lv_event_t* event) {
        auto* board = static_cast<Board*>(lv_event_get_user_data(event));
        if (!board->restore_full_buffer_) return;
        board->restore_full_buffer_ = false;
        // LVGL alternates buffers even after an unsubmitted FULL flush.
        // Start the next paint in the buffer that DMA isn't reading.
        const auto front = board->scanout_.Current();
        lv_display_set_buffers(board->display_, board->frames_[front ^ 1u],
            board->frames_[front], board->FrameBytes(), LV_DISPLAY_RENDER_MODE_FULL);
    }, LV_EVENT_REFR_READY, this);
    // LVGL redraws the complete trusted UI before guest composition. Render
    // directly into the two DMA buffers, starting away from scanout buffer 0.
    // Guest composition starts in FULL mode. The native shell can switch to
    // retained dirty rectangles after all guest pixels have been repainted.
    lv_display_set_buffers(display_, frames_[1], frames_[0], FrameBytes(), LV_DISPLAY_RENDER_MODE_FULL);
    lv_display_set_flush_cb(display_, Flush);
    if (esp_lv_decoder_init(&decoder_) != ESP_OK || !Espp4AInitializeJpegImages(decoder_)) return false;
    boot_.Show(display_);
    return true;
}

void Board::FrameReady() {
    surface_dirty_.store(true);
    if (ui_task_) xTaskNotifyGive(ui_task_);
}

void Board::RasterLoop() {
    for (;;) {
        (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        if (!pxa_esp_surface_has_pending_raster_draw()) continue;
        (void)pxa_esp_surface_prepare_latest_raster();
        FrameReady();
    }
}

void Board::Flush(lv_display_t* display, const lv_area_t* area, uint8_t* data) {
    auto* b = static_cast<Board*>(lv_display_get_user_data(display));
    b->ui_render_.NoteFlushedArea(area);
    if (area) b->ui_damage_pixels_ += uint64_t(lv_area_get_width(area)) * lv_area_get_height(area);
    if (!b->ui_render_.ShouldSubmit(display)) {
        lv_display_flush_ready(display);
        return;
    }
    const int64_t flush_started = esp_timer_get_time();
    if (b->paint_started_us_) {
        b->paint_us_ += flush_started - b->paint_started_us_;
        ++b->painted_frames_; b->paint_started_us_ = 0;
    }
    b->CollectCompletions();
    b->backdrop_ready_mask_ = 0;
    b->last_picture_us_ = b->alpha_deferred_until_ = 0;
    auto* output = reinterpret_cast<uint16_t*>(data);
    unsigned next;
    const uint8_t rotation = b->rotation_;
    while (b->pending_count_ == b->pending_.size()) {
        b->WaitScan(); b->CollectCompletions();
    }
    b->WaitScanoutLatch();
    if (rotation) {
        // The last Flush waited until scanout switched buffers. Compose and
        // rotate into the released native buffer while the other one scans.
        // Completed-frame bookkeeping is independent and remains two EOFs.
        next = b->scanout_.Current() ^ 1u;
    } else {
        next = output == b->frames_[0] ? 0 : 1;
        if (output != b->frames_[next] || b->pending_count_ == b->pending_.size()) abort();
    }
    const int width = b->LogicalWidth(), height = b->LogicalHeight();
    if (b->ui_render_.direct()) {
        // A guest may publish its first Surface after this pass selected
        // native rendering. Leave these retained pixels exclusively to LVGL;
        // repaint/composite on the following FULL pass instead.
        if (pxa_esp_surface_has_visible_surface()) {
            b->ui_render_.RequireFull();
            b->surface_dirty_ = true;
        }
        const bool overlay = pxa_board_performance_get(PXSYS_REFERENCE_PERFORMANCE_OVERLAY);
        if (overlay) pxa_board_performance_draw_rgb565(output, width, height, width,
            0, 0, width, height, false);
        b->ui_render_.OverlayDrawn(overlay);
        b->painted_revision_ = b->lvgl_revision_;
        ++b->ui_native_frames_;
        b->Submit(next, {}, b->ui_render_.TakeScanRows(height));
        lv_display_flush_ready(display);
        return;
    }
#ifdef PXA_ESPP4_ROTATION_SELFTEST
    static bool rotation_checked = false;
    if (rotation && !rotation_checked) {
        rotation_checked = true;
        (void)espp4_a::VerifyHardwareRotation(b->rotation_engine_, output, b->frames_[next], b->Width(), b->Height());
    }
#endif
    pxa_esp_surface_frame_t frame{};
    const int64_t acquire_started = esp_timer_get_time();
    const bool acquired = b->raster_task_ ? pxa_esp_surface_acquire_prepared(&frame, false)
                                          : pxa_esp_surface_acquire_latest(&frame);
    b->acquire_us_ += esp_timer_get_time() - acquire_started;
    if (acquired) {
        b->compose_masks_ = frame.opaque_ui_region_count;
        b->compose_guest_plane_ = frame.ui_alpha_plane.visible;
        b->compose_system_plane_ = frame.system_alpha_plane.visible;
    } else {
        pxa_esp_surface_present_info_t info{};
        if (pxa_esp_surface_get_present_info(&info) && info.visible) {
            ++b->missed_surfaces_;
            if (info.raster_pending && info.unobstructed &&
                !pxa_esp_surface_composition_required()) {
                // Keep scanning the last submitted image until a completed
                // game frame wakes the UI. Host dialogs still flush normally.
                ++b->held_surfaces_;
                b->restore_full_buffer_ = rotation == 0;
                lv_display_flush_ready(display);
                return;
            }
        }
    }
    const int64_t compose_start = esp_timer_get_time();
    b->painted_revision_ = b->lvgl_revision_;
    b->backdrop_uniform_ = acquired &&
        espp4_a::UniformBackdrop(frame, output, width, height, b->backdrop_color_);
    if (b->backdrop_uniform_)
        b->backdrop_picture_ = {frame.x, frame.y, frame.width, frame.height};
    if (acquired) espp4_a::Compose(frame, output, 0, 0, width, height, width, width, height);
    if (pxa_board_performance_get(PXSYS_REFERENCE_PERFORMANCE_OVERLAY))
        pxa_board_performance_draw_rgb565(output, width, height, width,
            0, 0, width, height, false);
    const int64_t compose_end = esp_timer_get_time();
    b->compose_us_ += compose_end - compose_start;
    ++b->composed_frames_;
    if (rotation) {
        b->rotation_engine_.Rotate(output, b->frames_[next], b->Width(), b->Height(), rotation);
        b->rotation_us_ += esp_timer_get_time() - compose_end;
        ++b->rotated_frames_;
    }
    if (acquired) pxa_esp_surface_release_frame(frame.lease);
    b->Submit(next, frame, {0, b->Height()});
    lv_display_flush_ready(display);
}

// Both LVGL and the opaque fullscreen path retain identical DMA ownership,
// complete-scan timestamps, input latency accounting and screenshot fences.
void Board::Submit(unsigned next, const pxa_esp_surface_frame_t& frame,
                   espp4_a::ScanRows rows, bool defer_latch) {
    const int64_t submit_started = esp_timer_get_time();
    // The IDF DPI driver flips its own buffer without copying and writes back
    // only the supplied scan lines. The EOF fence still covers the whole frame.
    const auto result = esp_lcd_panel_draw_bitmap(panel_, 0, rows.first, Width(), rows.end,
                                                 frames_[next] + rows.first * Width());
    const int64_t submitted = esp_timer_get_time();
    submit_us_ += submitted - submit_started;
    if (result != ESP_OK) {
        ESP_LOGE(kTag, "DSI presentation failed: %s", esp_err_to_name(result));
        abort(); // Buffer ownership is unknown after a failed presentation.
    }
    portENTER_CRITICAL(&scan_lock_);
    const uint32_t fence = scan_clock_.Fence();
    portEXIT_CRITICAL(&scan_lock_);
    pending_[(pending_head_ + pending_count_++) % pending_.size()] =
        {frame.frame_id, frame.input_timestamp_us, frame.raster_ready_tick_us,
         fence, next, capture_refresh_};
    scanout_.Submit(next, fence);
    latch_submitted_us_ = submitted;
    if (!defer_latch) WaitScanoutLatch();
    CollectCompletions();
    ApplyBacklight();
}

bool Board::PresentOpaqueSurface() {
    // Keep LVGL processing inputs and trusted UI. Skip painting only after a
    // completed clean LVGL frame; any later invalidation forces normal paint.
    const uint8_t rotation = rotation_;
    if (ui_render_.direct() || (rotation && !rotation_pixels_) || painted_revision_ != lvgl_revision_)
        return false;
    CollectCompletions();
    if (!PollScanoutLatch(true)) {
        // The latest frame is still owned by the Surface service. Retry at
        // the next EOF while touch and LVGL can keep processing.
        surface_dirty_ = true;
        return true;
    }
    while (pending_count_ == pending_.size()) { WaitScan(); CollectCompletions(); }
    pxa_esp_surface_frame_t frame{};
    const int64_t acquire_started = esp_timer_get_time();
    if (!raster_task_) (void)pxa_esp_surface_prepare_latest_raster();
    // The alpha-aware acquisition retains the visibility, modal and
    // fresh-frame gates. The backdrop path can blend a prepared guest plane.
    if (!pxa_esp_surface_acquire_prepared_native(&frame)) {
        ++direct_acquire_misses_; return false;
    }
    const int64_t acquired = esp_timer_get_time();
    const int width = LogicalWidth(), height = LogicalHeight();
    const bool direct_picture = espp4_a::CanRotateSurfaceDirect(frame, width, height);
    const bool covers_display = direct_picture || espp4_a::CoversDisplayOpaque(frame, width, height);
    const bool buffered_surface = frame.flags &
        (PXA_SURFACE_FLAG_GUEST_MAPPED | PXA_SURFACE_FLAG_HOST_PRODUCED);
    const auto& backdrop = backdrop_picture_;
    const bool same_backdrop = backdrop_uniform_ && backdrop.x == frame.x && backdrop.y == frame.y &&
        backdrop.width == frame.width && backdrop.height == frame.height;
    if (!covers_display && (!same_backdrop || !espp4_a::CanComposeOnBackdrop(frame))) {
        if (++direct_coverage_misses_ == 1)
            ESP_LOGI(kTag, "Opaque fallback: source=%ux%u stride=%lu xy=%ld,%ld format=%u masks=%u alpha=%u/%u target=%dx%d backdrop=%u",
                unsigned(frame.width), unsigned(frame.height), static_cast<unsigned long>(frame.stride_bytes),
                static_cast<long>(frame.x), static_cast<long>(frame.y), unsigned(frame.format),
                unsigned(frame.opaque_ui_region_count), unsigned(frame.ui_alpha_plane.visible),
                unsigned(frame.system_alpha_plane.visible), width, height, unsigned(backdrop_uniform_));
        pxa_esp_surface_release_frame(frame.lease);
        return false;
    }
    const bool guest_plane = frame.ui_alpha_plane.visible && !frame.suppress_guest_alpha;
    const uintptr_t source_identity = frame.native_payload ? reinterpret_cast<uintptr_t>(frame.native_payload)
                                                         : reinterpret_cast<uintptr_t>(frame.pixels);
    const bool same_picture = last_picture_us_ && frame.frame_id == last_picture_id_ &&
        source_identity == last_picture_pixels_;
    const bool perf_overlay = pxa_board_performance_get(PXSYS_REFERENCE_PERFORMANCE_OVERLAY);
    // Keep animated alpha updates with the next video frame when possible.
    // The first overlay, its removal and trusted UI still display immediately.
    // The deadline also presents a final alpha update if the video stalls.
    constexpr int64_t alpha_wait_us = 80000;
    if (same_picture && same_backdrop && guest_plane && compose_guest_plane_ && !perf_overlay &&
        buffered_surface && acquired - last_picture_us_ < alpha_wait_us) {
        alpha_deferred_until_ = last_picture_us_ + alpha_wait_us;
        ++alpha_deferred_;
        pxa_esp_surface_release_frame(frame.lease);
        return true;
    }
    if (!same_picture) {
        last_picture_pixels_ = source_identity;
        last_picture_id_ = frame.frame_id;
        last_picture_us_ = acquired;
    }
    const unsigned next = scanout_.Current() ^ 1u;
    auto* output = rotation ? rotation_pixels_ : frames_[next];
    acquire_us_ += acquired - acquire_started;
    const unsigned backdrop_bit = 1u << next;
    const bool clean_backdrop = !covers_display && !rotation && !perf_overlay &&
        espp4_a::KeepsOpaqueBackdrop(frame, width, height);
    espp4_a::ScanRows scan_rows{0, Height()};
    if (clean_backdrop && (backdrop_ready_mask_ & backdrop_bit) &&
        frame.x == 0 && frame.width == width && frame.height <= height) {
        const int top = frame.y ? frame.y : (height - frame.height) / 2;
        if (top >= 0 && top <= height - frame.height)
            scan_rows = {top, top + frame.height};
    }
    if (!covers_display) {
        if (!(clean_backdrop && (backdrop_ready_mask_ & backdrop_bit)) &&
            !espp4_a::FillOpaqueBackdrop(frame, output, width, height, backdrop_color_)) {
            pxa_esp_surface_release_frame(frame.lease);
            return false;
        }
        ++direct_backdrop_frames_;
    }
    if (clean_backdrop) backdrop_ready_mask_ |= backdrop_bit;
    else backdrop_ready_mask_ &= ~backdrop_bit;
    // The decoder's front end runs at priority 5 on this core. Let a
    // completed display DMA reach the next scan before decoding resumes.
    // Both the DMA copy and the latch wait block without consuming the CPU.
    constexpr UBaseType_t presentation_priority = 6;
    const auto previous_priority = uxTaskPriorityGet(nullptr);
    const bool direct_rotation = rotation && direct_picture;
    const bool native_candidate = frame.native_draw && !perf_overlay && direct_picture;
    const bool dma_path = native_candidate || !rotation || (direct_rotation && rotation_engine_.HardwareActive());
    const bool expedite = dma_path && buffered_surface &&
        previous_priority < presentation_priority;
    if (expedite) vTaskPrioritySet(nullptr, presentation_priority);
    bool native = false;
    if (native_candidate) {
        // The UI thread owns the released LCD framebuffer until Submit.
        // Opaque content, its geometry and the overlay state all belong to
        // the acquired lease; independent Guest preparations cannot alter it.
        const pxa_esp_surface_native_target_t target{
            frames_[next], FrameBytes(), uint32_t(Width()) * 2, Width(), Height(), rotation};
        native = frame.native_draw(frame.native_payload,&target);
        native_blits_ += native;
    }
    if (!native && !frame.pixels && !pxa_esp_surface_materialize_frame(&frame)) {
        pxa_esp_surface_release_frame(frame.lease);
        if (expedite) vTaskPrioritySet(nullptr,previous_priority);
        return false;
    }
    if (!native && !direct_rotation) espp4_a::Compose(frame, output, 0, 0, width, height, width, width, height);
    if (!direct_rotation && perf_overlay)
        pxa_board_performance_draw_rgb565(output, width, height, width,
            0, 0, width, height, false);
    const int64_t composed = esp_timer_get_time();
    compose_us_ += composed - acquired; ++composed_frames_;
    if (rotation && !native) {
        rotation_engine_.Rotate(direct_rotation ? reinterpret_cast<const uint16_t*>(frame.pixels) : output,
            frames_[next], Width(), Height(), rotation);
    }
    // Native video and direct rotation bypass Compose. Keep the same frame
    // lease while applying the guest plane, below the performance overlay.
    if (guest_plane && (native || direct_rotation))
        espp4_a::BlendGuestPlaneToNative(frame, frames_[next], Width(), Height(), rotation);
    if (rotation && !native) {
        if (direct_rotation && perf_overlay) {
            const int left=(width-PXA_BOARD_PERFORMANCE_OVERLAY_WIDTH)/2;
            pxa_board_performance_draw_rgb565(performance_pixels_.data(),width,height,
                PXA_BOARD_PERFORMANCE_OVERLAY_WIDTH,left,0,PXA_BOARD_PERFORMANCE_OVERLAY_WIDTH,
                PXA_BOARD_PERFORMANCE_OVERLAY_HEIGHT,false);
            espp4_a::OverlayRgb565RectToNative(performance_pixels_.data(),frames_[next],left,0,
                PXA_BOARD_PERFORMANCE_OVERLAY_WIDTH,PXA_BOARD_PERFORMANCE_OVERLAY_HEIGHT,Width(),Height(),rotation);
        }
        rotation_us_ += esp_timer_get_time() - composed; ++rotated_frames_;
    } else ++direct_native_frames_;
    ++direct_frames_;
    compose_masks_ = compose_system_plane_ = 0;
    compose_guest_plane_ = guest_plane;
    pxa_esp_surface_release_frame(frame.lease);
    // For rotated frames LVGL paints into separate scratch memory, so it
    // can continue while the display latches this submitted native buffer.
    Submit(next, frame, scan_rows, rotation != 0);
    if (!rotation) {
        // Submit waited for the DMA latch. Only the old scanout buffer is
        // writable now. Rebind LVGL through its public buffer API so its next
        // FULL repaint also starts in that released buffer, including captures.
        lv_display_set_buffers(display_, frames_[next ^ 1u], frames_[next], FrameBytes(),
            LV_DISPLAY_RENDER_MODE_FULL);
    }
    if (expedite) vTaskPrioritySet(nullptr, previous_priority);
    return true;
}

void Board::UpdateUiRenderMode() {
    const bool direct = ui_render_.Desired(PXA_ESPP4_NATIVE_UI_DIRECT,
        pxa_esp_surface_has_visible_surface(), rotation_.load());
    if (!ui_render_.NeedsChange(direct)) return;
    CollectCompletions();
    while (pending_count_) { WaitScan(); CollectCompletions(); }
    const uint8_t rotation = rotation_.load();
    const auto scanout = scanout_.Current();
    ui_render_.Configure(display_, rotation ? rotation_pixels_ : frames_[scanout ^ 1u],
        rotation ? nullptr : frames_[scanout], FrameBytes(), direct);
    backdrop_uniform_ = false;
    painted_revision_ = UINT32_MAX;
    surface_dirty_ = true;
}

bool IRAM_ATTR Board::FrameComplete(esp_lcd_panel_handle_t, esp_lcd_dpi_panel_event_data_t*, void* c) {
    auto* b = static_cast<Board*>(c);
    portENTER_CRITICAL_ISR(&b->scan_lock_);
    b->scan_clock_.Complete(uint32_t(esp_timer_get_time()));
    const bool wake_ui = b->scan_wake_requested_;
    b->scan_wake_requested_ = false;
    portEXIT_CRITICAL_ISR(&b->scan_lock_);
    BaseType_t woken = pdFALSE;
    xSemaphoreGiveFromISR(b->frame_done_, &woken);
    if (wake_ui && b->ui_task_) vTaskNotifyGiveFromISR(b->ui_task_, &woken);
    return woken == pdTRUE;
}

#if CONFIG_ESP32P4_REV_MIN_FULL >= 300
bool IRAM_ATTR Board::Vsync(esp_lcd_panel_handle_t, esp_lcd_dpi_panel_event_data_t*, void* c) {
    auto* b = static_cast<Board*>(c);
    portENTER_CRITICAL_ISR(&b->scan_lock_);
    b->vsync_timing_.Record(uint32_t(esp_timer_get_time()));
    portEXIT_CRITICAL_ISR(&b->scan_lock_);
    return false;
}
#endif

void Board::ApplyBacklight() {
    const bool on = screen_on_ && backlight_ready_.load();
    const uint32_t state = (uint32_t(on) << 16) | (uint32_t(light_.percent()) << 8) |
                           light_.idle_dim_percent();
    if (light_state_.exchange(state) != state)
        ESP_LOGI(kTag, "Backlight: enabled=%u brightness=%u idle_limit=%u", unsigned(on),
                 unsigned(light_.percent()), unsigned(light_.idle_dim_percent()));
    light_.Apply(on);
}

void Board::WaitScan() {
    if (xSemaphoreTake(frame_done_, pdMS_TO_TICKS(200)) != pdTRUE) {
        ESP_LOGE(kTag, "DSI scanout stalled");
        abort();
    }
}

bool Board::PollScanoutLatch(bool wake_on_latch) {
    if (!scanout_.Waiting()) return true;
    portENTER_CRITICAL(&scan_lock_);
    const bool latched = scanout_.Poll(scan_clock_);
    if (!latched && wake_on_latch) scan_wake_requested_ = true;
    portEXIT_CRITICAL(&scan_lock_);
    if (!latched && esp_timer_get_time() - latch_submitted_us_ >= 200000) {
        ESP_LOGE(kTag, "DSI scanout stalled before framebuffer latch");
        abort();
    }
    return latched;
}

void Board::WaitScanoutLatch() {
    if (PollScanoutLatch()) return;
    const auto started = esp_timer_get_time();
    do { WaitScan(); } while (!PollScanoutLatch());
    scan_wait_us_ += esp_timer_get_time() - started;
}

void Board::CollectCompletions() {
    (void)PollScanoutLatch();
    while (pending_count_) {
        const auto& p = pending_[pending_head_];
        uint64_t timestamp;
        portENTER_CRITICAL(&scan_lock_);
        const bool ready = scan_clock_.Timestamp(p.fence, esp_timer_get_time(), timestamp);
        portEXIT_CRITICAL(&scan_lock_);
        if (!ready) break;
        front_ = p.buffer; frame_valid_ = true;
        completed_us_ = timestamp; ++completed_;
        if (!p.capture) pxa_board_performance_note_frame();
        pxa_esp_surface_note_display_frame_presented(timestamp);
        if (p.frame_id) {
            pxa_esp_surface_note_game_frame_presented(p.frame_id, timestamp);
            pxa_esp_surface_note_display_latency(p.frame_id, p.input_us, p.raster_us, timestamp);
        }
        pending_head_ = (pending_head_ + 1) % pending_.size();
        --pending_count_;
    }
}

void Board::InitialFrame() {
    if (!Lock(1000)) return;
    lv_lock();
    lv_obj_invalidate(lv_display_get_screen_active(display_));
    lv_refr_now(display_);
    CollectCompletions();
    while (pending_count_) { WaitScan(); CollectCompletions(); }
    if (!backlight_ready_.load() && frame_valid_) {
        // Let the TDDI settle with a fully scanned logo, keeping PWM at zero.
        vTaskDelay(pdMS_TO_TICKS(100));
        backlight_ready_ = true;
        ApplyBacklight();
        ESP_LOGI(kTag, "Boot logo visible at %lu ms, completed scan=%llu us",
            static_cast<unsigned long>(esp_log_timestamp()), completed_us_);
    }
    lv_unlock(); Unlock();
}

bool Board::SetRotation(uint8_t rotation) {
    if (rotation > 3) return false;
    if (rotation == rotation_) return true;
    backdrop_uniform_ = false;
    painted_revision_ = UINT32_MAX;
    if (rotation && !rotation_pixels_) {
        rotation_pixels_ = static_cast<uint16_t*>(heap_caps_aligned_alloc(CONFIG_CACHE_L2_CACHE_LINE_SIZE, FrameBytes(),
            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (!rotation_pixels_) return false;
    }
    CancelPointers();
    touch_blocked_ = pressed_;
    for (auto* pointer : pointers_) if (pointer) lv_indev_reset(pointer, nullptr);
    while (pending_count_) { WaitScan(); CollectCompletions(); }
    rotation_ = rotation;
    /* This port owns pixel/input rotation. Keep LVGL's rotation at zero:
     * its pointer processor otherwise rotates already-logical input again. */
    lv_display_set_resolution(display_, LogicalWidth(), LogicalHeight());
    ui_render_.Configure(display_, rotation ? rotation_pixels_ : frames_[front_ ^ 1u],
        rotation ? nullptr : frames_[front_], FrameBytes(), false);
    frame_valid_ = false;
    lv_obj_invalidate(lv_display_get_screen_active(display_));
    surface_dirty_ = true;
    /* Drop PXADB's accepted pointer ownership as well as the board queues. */
    if (takeover_) takeover_(takeover_context_);
    if (ui_task_) xTaskNotifyGive(ui_task_);
    return true;
}
bool Board::Wake() {
    const bool woke = !screen_on_;
    screen_on_ = true; ApplyBacklight();
    lv_display_trigger_activity(display_);
    return woke;
}

}  // namespace espp4_a

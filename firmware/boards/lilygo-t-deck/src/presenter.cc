// SPDX-License-Identifier: MIT
#include "t_deck.h"
#include <algorithm>
#include <cstring>
#include <driver/gpio.h>
#include <driver/spi_master.h>
#include <esp_heap_caps.h>
#include <esp_attr.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/idf_additions.h>
#include <pxa_board_common/rgb_port.h>

namespace lilygo_t_deck {

// Kconfig omits disabled boolean symbols from sdkconfig.h.
#ifndef CONFIG_PXA_TDECK_LCD_INVERT
#define CONFIG_PXA_TDECK_LCD_INVERT 0
#endif

#ifndef CONFIG_PXA_TDECK_LCD_PSRAM_DMA_DIRECT
#define CONFIG_PXA_TDECK_LCD_PSRAM_DMA_DIRECT 0
#endif

constexpr size_t kPixels = kWidth * kHeight;
constexpr size_t kFrameBytes = kPixels * sizeof(uint16_t);
constexpr UBaseType_t kLcdPriority = kPresentPriority + 1;
constexpr size_t kOutputAlignment = 64;
// Reserve a full-frame SPI transfer for direct PSRAM DMA. Bound each color
// transfer to four lines when the driver needs an internal bounce buffer.
constexpr bool kDirectDma = CONFIG_PXA_TDECK_LCD_PSRAM_DMA_DIRECT;
constexpr size_t kDmaBytes = kDirectDma ? kFrameBytes : kNativeWidth * 4 * sizeof(uint16_t);
constexpr char kCaptureSource[] = "st7789-native-completed";
static_assert(kFrameBytes % kOutputAlignment == 0);

bool TDeck::InitializeDisplay() {
    if (!backlight_.Initialize(75)) return false;
    // The SD card answers on MISO and needs transfers longer than a DMA chunk.
    const spi_bus_config_t bus = {
        .mosi_io_num = kSpiMosi, .miso_io_num = kSpiMiso, .sclk_io_num = kSpiClock,
        .quadwp_io_num = -1, .quadhd_io_num = -1,
        .max_transfer_sz = int(std::max(kDmaBytes, size_t(4092))),
    };
    if (spi_bus_initialize(SPI2_HOST, &bus, SPI_DMA_CH_AUTO) != ESP_OK) return false;
    (void)gpio_set_pull_mode(gpio_num_t(kSpiMiso), GPIO_PULLUP_ONLY);
    const esp_lcd_panel_io_spi_config_t io = {
        .cs_gpio_num = gpio_num_t(kLcdCs), .dc_gpio_num = gpio_num_t(kLcdDc), .spi_mode = 0,
        .pclk_hz = CONFIG_PXA_TDECK_LCD_CLOCK_HZ, .trans_queue_depth = 4,
        .user_ctx = this,
        .lcd_cmd_bits = 8, .lcd_param_bits = 8,
        .flags = {.psram_dma_direct = kDirectDma},
    };
    if (esp_lcd_new_panel_io_spi(esp_lcd_spi_bus_handle_t(SPI2_HOST), &io, &io_) != ESP_OK)
        return false;

    // Query the SPI master only after the LCD IO has registered its device.
    size_t max_transfer_bytes = 0;
    if (spi_bus_get_max_transaction_len(SPI2_HOST, &max_transfer_bytes) != ESP_OK ||
        max_transfer_bytes < sizeof(uint16_t)) {
        ESP_LOGE(kTag, "Cannot determine LCD DMA capacity");
        return false;
    }
    const size_t dma_chunk_bytes = std::min(max_transfer_bytes, kDmaBytes);
    if (!panel_.Initialize(io_, dma_chunk_bytes)) return false;
    ESP_LOGI(kTag, "LCD DMA: direct_psram=%d chunk=%u frame=%u alignment=%u",
             kDirectDma, unsigned(dma_chunk_bytes), unsigned(kFrameBytes),
             unsigned(kOutputAlignment));

    dma_done_ = xSemaphoreCreateBinary();
    frame_ = static_cast<uint16_t*>(heap_caps_aligned_calloc(kOutputAlignment, kPixels, sizeof(uint16_t),
                                                     MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    for (auto& native : native_frames_)
        native = static_cast<uint16_t*>(heap_caps_aligned_alloc(kOutputAlignment, kFrameBytes,
                                              MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    free_outputs_ = xQueueCreateStatic(2, sizeof(uint8_t), free_items_, &free_queue_storage_);
    ready_outputs_ = xQueueCreateStatic(2, sizeof(Output), ready_items_, &ready_queue_storage_);
    // LVGL draws directly into the retained logical PSRAM frame, as on
    // PAI Touch. Small partial buffers repeatedly walk text/shadow draw tasks.
    // SPI reads separate rotated outputs, so no second logical buffer is needed.
    if (!dma_done_ || !frame_ || !native_frames_[0] || !native_frames_[1] ||
        !free_outputs_ || !ready_outputs_) return false;
    for (uint8_t index = 0; index < 2; ++index) xQueueSend(free_outputs_, &index, 0);
    const auto lcd_task = [](void* context) { static_cast<TDeck*>(context)->SubmitFrames(); };
    bool lcd_started = false;
#if CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM
    lcd_started = xTaskCreatePinnedToCoreWithCaps(lcd_task, "tdeck_lcd", 4096, this, kLcdPriority,
        nullptr, 0, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) == pdPASS;
#endif
    if (!lcd_started && xTaskCreatePinnedToCore(lcd_task, "tdeck_lcd", 4096, this, kLcdPriority,
        nullptr, 0) != pdPASS) return false;
    display_mutex_ = xSemaphoreCreateRecursiveMutex();
    if (!display_mutex_) return false;
    lv_init();
    lv_tick_set_cb([]() -> uint32_t { return uint32_t(esp_timer_get_time() / 1000); });
    if (!LockDisplay(1000)) return false;
    lv_lock();
    display_ = lv_display_create(kWidth, kHeight);
    if (display_) {
        lv_display_set_color_format(display_, LV_COLOR_FORMAT_RGB565);
        lv_display_set_user_data(display_, this);
        lv_display_set_buffers(display_, frame_, nullptr, kFrameBytes, LV_DISPLAY_RENDER_MODE_DIRECT);
        if (!lv_display_get_buf_active(display_)) {
            ESP_LOGE(kTag, "LVGL rejected the aligned SPI draw buffers");
            lv_unlock();
            UnlockDisplay();
            return false;
        }
        lv_display_set_flush_cb(display_, Flush);
        boot_screen_.Show(display_);
        lv_display_add_event_cb(display_, [](lv_event_t* event) {
            auto* self = static_cast<TDeck*>(lv_event_get_user_data(event));
            if (lv_event_get_code(event) == LV_EVENT_INVALIDATE_AREA) {
                self->refresh_.Invalidated();
                if (self->direct_active_) {
                    // Direct scanout bypasses frame_, so its untouched tiles
                    // are stale. The first trusted overlay must compose the
                    // whole current Surface, not just its own dirty strip.
                    auto* area = static_cast<lv_area_t*>(lv_event_get_param(event));
                    *area = {0, 0, kWidth - 1, kHeight - 1};
                }
            } else if (lv_event_get_code(event) == LV_EVENT_RENDER_START) {
                self->ui_trace_.Begin();
                self->flush_damage_ = {kWidth, kHeight, 0, 0};
                self->direct_active_ = false;
                self->refresh_.BeginRender();
                self->surface_acquired_ = pxa_esp_surface_acquire_latest(&self->surface_);
            } else if (lv_event_get_code(event) == LV_EVENT_RENDER_READY) {
                self->ui_trace_.End(kTag, self->surface_acquired_, true);
                self->refresh_.EndRender();
                if (self->surface_acquired_) {
                    // DMA reads our rotated output frame, never the borrowed Surface.
                    pxa_esp_surface_release_frame(self->surface_.lease);
                    self->surface_acquired_ = false;
                }
            }
        }, LV_EVENT_ALL, this);
        pxa_esp_surface_set_frame_ready_callback([](void* context) {
            auto* self = static_cast<TDeck*>(context);
            self->surface_dirty_.store(true, std::memory_order_release);
            if (const auto task = self->ui_task_.load(std::memory_order_acquire)) xTaskNotifyGive(task);
        }, this);
        (void)pxa_esp_game_render_set_scale_profile(
            PXA_GAME_RENDER_SCALE_MASK_1X | PXA_GAME_RENDER_SCALE_MASK_2X |
                PXA_GAME_RENDER_SCALE_MASK_4X, PXA_GAME_RENDER_SCALE_1X);
    }
    const bool ready = display_ && esp_lv_decoder_init(&decoder_) == ESP_OK;
    lv_unlock();
    UnlockDisplay();
    ESP_ERROR_CHECK(panel_.DisplayOn());
    ESP_LOGI(kTag, "Native portrait: logical=%dx%d output=%dx%d, "
             "tiled rotation, double-buffered %d MHz SPI, no TE",
             kWidth, kHeight, kNativeWidth, kNativeHeight,
             CONFIG_PXA_TDECK_LCD_CLOCK_HZ / 1000000);
    // The backlight stays off until a complete frame has reached the panel.
    return ready;
}

void TDeck::ShowInitialFrame() {
    if (!display_ || !LockDisplay(2000)) return;
    lv_lock();
    if (backlight_started_) boot_screen_.Hide();
    lv_obj_invalidate(lv_display_get_screen_active(display_));
    lv_refr_now(display_);
    lv_unlock();
    // The SPI worker owns the output buffers and does not need the UI lock.
    // Enable the backlight only once the entire first frame has reached GRAM.
    while (pending_outputs_.load(std::memory_order_acquire)) {
        if (xSemaphoreTake(dma_done_, pdMS_TO_TICKS(1000)) != pdTRUE) break;
    }
    if (!backlight_started_ && frame_ready_.load(std::memory_order_acquire)) {
        backlight_started_ = true;
        ApplyBacklight();
        ESP_LOGI(kTag, "Boot frame visible at %lu ms", static_cast<unsigned long>(esp_log_timestamp()));
    }
    UnlockDisplay();
}

void TDeck::Flush(lv_display_t* display, const lv_area_t* area, uint8_t* bytes) {
    auto* self = static_cast<TDeck*>(lv_display_get_user_data(display));
    auto& damage = self->flush_damage_;
    damage = {std::min(damage.x1, area->x1), std::min(damage.y1, area->y1),
              std::max(damage.x2, area->x2), std::max(damage.y2, area->y2)};
    if (++self->flush_count_ <= 2)
        ESP_LOGI(kTag, "LCD flush %lu: (%ld,%ld)-(%ld,%ld), last=%d",
                 static_cast<unsigned long>(self->flush_count_), long(area->x1), long(area->y1),
                 long(area->x2), long(area->y2), int(lv_display_flush_is_last(display)));
    // DIRECT mode supplies the full framebuffer base even for a dirty rectangle.
    auto* pixels = reinterpret_cast<uint16_t*>(bytes) + area->y1 * kWidth + area->x1;
    const int width = lv_area_get_width(area), height = lv_area_get_height(area);
    constexpr size_t stride = kWidth;
    self->ui_trace_.Tile();
    auto phase = self->ui_trace_.Mark();
    if (self->surface_acquired_)
        Compose(self->surface_, pixels, area->x1, area->y1, width, height, stride);
    self->ui_trace_.Add(pxa::board::LcdRenderTrace::Compose, phase);
    // Dirty pixels already live at their final logical offsets in frame_.
    if (!lv_display_flush_is_last(display)) {
        lv_display_flush_ready(display);
        return;
    }
    phase = self->ui_trace_.Mark();
    const uint8_t output = self->AcquireOutput();
    self->ui_trace_.Add(pxa::board::LcdRenderTrace::Wait, phase);
    phase = self->ui_trace_.Mark();
    self->RotateOutput(self->frame_, kWidth, self->native_frames_[output]);
    self->ui_trace_.Add(pxa::board::LcdRenderTrace::Rotate, phase);
    self->QueueOutput(output, self->refresh_.content(),
                      self->surface_acquired_ ? &self->surface_ : nullptr,
                      RotateWindow(damage.x1, damage.y1, damage.x2, damage.y2, kRotation));
    // The source and LVGL tiles are no longer borrowed. SPI owns a separate
    // native output until the submit task has drained every queued chunk.
    lv_display_flush_ready(display);
}

uint8_t TDeck::AcquireOutput() {
    uint8_t index;
    xQueueReceive(free_outputs_, &index, portMAX_DELAY);
    return index;
}

void TDeck::QueueOutput(uint8_t index, bool content, const pxa_esp_surface_frame_t* frame,
                         NativeWindow window) {
    if (DrawPerformanceOverlay(native_frames_[index]) || frame) window = {};
    const Output output{index, content, window, frame ? frame->frame_id : 0,
        frame ? frame->input_timestamp_us : 0, frame ? frame->raster_ready_tick_us : 0};
    pending_outputs_.fetch_add(1, std::memory_order_release);
    xQueueSend(ready_outputs_, &output, portMAX_DELAY);
}

void TDeck::SubmitFrames() {
    Output output;
    bool refresh_entire_panel = true;
    for (;;) {
        xQueueReceive(ready_outputs_, &output, portMAX_DELAY);
        const uint64_t transfer_started = transfer_trace_.Begin();
        const auto result = panel_.Draw(native_frames_[output.index],
                                        refresh_entire_panel ? NativeWindow{} : output.window);
        // A no-command parameter transaction drains SPI's queue, including
        // partial submissions on error. Never recycle a buffer before this.
        ESP_ERROR_CHECK(esp_lcd_panel_io_tx_param(io_, -1, nullptr, 0));
        // A failed partial update can leave stale panel pixels. The next
        // output still carries a complete frame and can restore the panel.
        refresh_entire_panel = result != ESP_OK;
        transfer_trace_.End(kTag, transfer_started, result == ESP_OK);
        if (result == ESP_OK) {
            completed_output_.store(output.index, std::memory_order_release);
            const uint64_t completed_us = esp_timer_get_time();
            completed_us_low_.store(uint32_t(completed_us));
            pxa_esp_surface_note_display_frame_presented(completed_us);
            if (output.frame_id) {
                pxa_esp_surface_note_display_latency(output.frame_id, output.input_timestamp_us,
                                                     output.raster_ready_tick_us, completed_us);
                pxa_esp_surface_note_game_frame_presented(output.frame_id, completed_us);
            }
            completed_frames_.fetch_add(1, std::memory_order_release);
            if (output.content) completed_content_frames_.fetch_add(1, std::memory_order_release);
            frame_ready_.store(true, std::memory_order_release);
        } else ESP_LOGE(kTag, "LCD submission failed: %s", esp_err_to_name(result));
        xQueueSend(free_outputs_, &output.index, portMAX_DELAY);
        pending_outputs_.fetch_sub(1, std::memory_order_release);
        xSemaphoreGive(dma_done_);
    }
}

bool TDeck::Capture(uint16_t* pixels, size_t count, pxadb::TestControlCaptureInfo* info) {
    if (!pixels || count < kPixels || !frame_ready_.load() || !LockDisplay(1000)) {
        ESP_LOGW(kTag, "Capture unavailable: ready=%d flushing=%d completed=%lu",
                 int(frame_ready_.load()), int(pending_outputs_.load()),
                 static_cast<unsigned long>(completed_frames_.load()));
        return false;
    }
    lv_lock();
    const auto deadline = xTaskGetTickCount() + pdMS_TO_TICKS(500);
    while (pending_outputs_.load(std::memory_order_acquire) &&
           int32_t(deadline - xTaskGetTickCount()) > 0)
        xSemaphoreTake(dma_done_, pdMS_TO_TICKS(10));
    const int output = completed_output_.load(std::memory_order_acquire);
    const bool complete = !pending_outputs_.load(std::memory_order_acquire) && output >= 0;
    if (complete) {
        CaptureRotatedRgb565<kWireOrder>(native_frames_[output], pixels, kWidth, kHeight, kRotation);
        if (info) {
            info->width = kWidth; info->height = kHeight; info->stride_bytes = kWidth * 2;
            info->frame_id = completed_frames_.load();
            const uint64_t now = esp_timer_get_time();
            info->completed_timestamp_us = now - uint32_t(uint32_t(now) - completed_us_low_.load());
            info->source = kCaptureSource;
        }
    }
    lv_unlock();
    UnlockDisplay();
    return complete;
}

void TDeck::RotateOutput(const uint16_t* source, size_t stride, uint16_t* output) {
    RotateRgb565<kWireOrder>(source, stride, output, kWidth, kHeight, kRotation);
}

void TDeck::PollPresentation() {
    // NVS, logging and FPS sampling belong on the UI task, never in the DMA ISR.
    const uint32_t completed = completed_content_frames_.load(std::memory_order_acquire);
    while (sampled_content_frames_ != completed) {
        ++sampled_content_frames_;
        pxa_board_performance_note_frame();
    }
    const bool content = surface_dirty_.exchange(false, std::memory_order_acq_rel);
    bool diagnostic = false;
    const uint32_t fps = pxa_board_performance_refresh();
    const bool enabled = pxa_board_performance_get(PXSYS_REFERENCE_PERFORMANCE_OVERLAY);
    if (screen_on_ && frame_ready_.load(std::memory_order_acquire) &&
        (enabled != overlay_enabled_ || (enabled && fps != overlay_fps_))) {
        overlay_enabled_ = enabled;
        overlay_fps_ = fps;
        constexpr int left = (kWidth - PXA_BOARD_PERFORMANCE_OVERLAY_WIDTH) / 2;
        const lv_area_t area = {left, 0, left + PXA_BOARD_PERFORMANCE_OVERLAY_WIDTH - 1,
                               PXA_BOARD_PERFORMANCE_OVERLAY_HEIGHT - 1};
        if (direct_active_) diagnostic = true;
        else {
            refresh_.BeginDiagnosticInvalidation();
            lv_obj_invalidate_area(lv_display_get_screen_active(display_), &area);
            refresh_.EndDiagnosticInvalidation();
        }
    }
    if (!content && !diagnostic) return;
    pxa_esp_surface_frame_t frame{};
    // Leave the mailbox to LVGL when a trusted overlay or pointer needs it.
    // Releasing a GuestMapped frame here would return its pixels to the Guest
    // before the LVGL refresh could compose them. The direct acquisition also
    // enforces the fresh-frame barrier after closing a modal or Recents.
    const bool composition = pxa_esp_surface_composition_required();
    const bool acquired = !composition && pxa_esp_surface_acquire_latest_native_for_direct(&frame);
    bool direct = acquired && CanPresentDirectly(frame, false, false);
    if (direct) {
        const uint8_t output = AcquireOutput();
        bool drawn = false;
        // QueueOutput adds the performance overlay to the completed native frame.
        if (frame.native_draw && frame.width == kWidth && frame.height == kHeight) {
            constexpr uint8_t rotation = kRotation == LandscapeRotation::Deg270 ? 1 : 3;
            const pxa_esp_surface_native_target_t target{native_frames_[output], kFrameBytes,
                kNativeWidth * 2, kNativeWidth, kNativeHeight, rotation};
            drawn = frame.native_draw(frame.native_payload, &target);
        }
        if (!drawn && (frame.pixels || pxa_esp_surface_materialize_frame(&frame))) {
            const auto* pixels = reinterpret_cast<const uint16_t*>(frame.pixels);
            if (frame.width == kWidth)
                RotateOutput(pixels, frame.stride_bytes / 2, native_frames_[output]);
            else
                RotateScaledRgb565<kWireOrder>(pixels, frame.stride_bytes / 2, native_frames_[output],
                                  frame.width, frame.height, kWidth / frame.width, kRotation);
            drawn = true;
        }
        direct = drawn;
        if (drawn) {
            pxa_esp_surface_release_frame(frame.lease);
            QueueOutput(output, content, &frame);
        } else {
            // No transfer owns this index. Recycle it before invalidating LVGL.
            xQueueSend(free_outputs_, &output, portMAX_DELAY);
        }
    }
    if (!direct) {
        if (acquired) pxa_esp_surface_release_frame(frame.lease);
        lv_obj_invalidate(lv_display_get_screen_active(display_));
    }
    direct_active_ = direct;
}

bool TDeck::DrawPerformanceOverlay(uint16_t* native) {
    if (!pxa_board_performance_get(PXSYS_REFERENCE_PERFORMANCE_OVERLAY)) return false;
    constexpr int width = PXA_BOARD_PERFORMANCE_OVERLAY_WIDTH;
    constexpr int height = PXA_BOARD_PERFORMANCE_OVERLAY_HEIGHT;
    constexpr int left = (kWidth - width) / 2;
    uint16_t patch[width * height]{};
    pxa_board_performance_draw_rgb565(patch, kWidth, kHeight, width,
                                     left, 0, width, height, false);
    RotateRgb565Patch<kWireOrder>(patch, width, native, kWidth, kHeight,
                     left, 0, width, height, kRotation);
    return true;
}

}  // namespace lilygo_t_deck

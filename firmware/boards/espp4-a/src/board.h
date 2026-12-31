// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "espp4_carrier.h"
#include "espp4_a_audio.h"
#include "espp4_a_panel.h"
#include "espp4_a_rotation.h"
#include "espp4_a_scanout.h"
#include "espp4_a_surface.h"
#include "espp4_a_touch.h"
#include "espp4_a_ui_render.h"

#include <array>
#include <atomic>
#include <driver/gpio.h>
#include <esp_attr.h>
#include <esp_lcd_mipi_dsi.h>
#include <esp_lcd_touch_st7123.h>
#include <esp_lv_decoder.h>
#include <pxa/display_rotation.h>
#include <pxa/pxa_debug_install.h>
#include <pxa/pxa_host.h>
#include <pxa_board_common/boot_screen.h>
#include <pxa_board_common/ledc_backlight.h>
#include <pxa_board_common/selected.h>
#include <pxadb/pxadb_service.h>
#include <pxadb_pointer_samples.h>

namespace espp4_a {

inline constexpr auto& kTag = Carrier::kTag;
inline constexpr auto kSystemKey = gpio_num_t(PXA_ESPP4_SYSTEM_KEY_GPIO);
// Presentation raises the UI task for one frame. Its current priority can be
// one it inherited through the display mutex, so restore this value instead.
inline constexpr UBaseType_t kUiTaskPriority = 4;

// One DRAM-resident instance owns the ISR, the UI task and the backing buffers.
// Only the pxa_board_port_t descriptor is exported to the product.
class Board {
public:
    bool Initialize();
    bool Lock(uint32_t ms);
    void Unlock() { xSemaphoreGiveRecursive(mutex_); }
    lv_display_t* display() { return display_; }
    void Attach(pxsys_standard_system_t*, pxsys_reference_lvgl_t*);
    void InitialFrame();
    bool SetWifi(bool);
    bool SetLevel(pxsys_level_control_t, uint8_t);
    void Dim(bool on, uint8_t value) { light_.SetIdleDim(on, value); ApplyBacklight(); }
    void ScreenOff() {
        if (pxa_install_input_blocked()) return;
        screen_on_ = false; ApplyBacklight();
        pxa_esp_surface_set_display_unlocked(false);
        (void)pxa_host_set_display_interactive(false);
    }
    bool Wake();
    bool Capture(uint16_t*, size_t, bool, pxadb::TestControlCaptureInfo* = nullptr);
    bool Diagnostics();
    void PrepareCatalogStorage();
    bool SetRotation(uint8_t rotation);
    void DisplayProfile(pxsys_display_profile_t* profile) const {
        pxsys_display_profile_init(profile, Width(), Height());
        profile->density_dpi = panel_profile_->density_dpi;
        profile->shape = PXSYS_DISPLAY_SHAPE_RECTANGLE;
    }
    uint32_t LogicalWidth() const { return pxa_display_logical_width(Width(), Height(), rotation_.load()); }
    uint32_t LogicalHeight() const { return pxa_display_logical_height(Width(), Height(), rotation_.load()); }
    void DisplaySize(uint16_t* w, uint16_t* h) const {
        const uint8_t r = rotation_.load();
        *w = pxa_display_logical_width(Width(), Height(), r);
        *h = pxa_display_logical_height(Width(), Height(), r);
    }
private:
    uint16_t Width() const { return panel_profile_->width; }
    uint16_t Height() const { return panel_profile_->height; }
    size_t FramePixels() const { return size_t(Width()) * Height(); }
    size_t FrameBytes() const { return FramePixels() * sizeof(uint16_t); }
    bool InitializeDisplay();
    bool InitializeInput();
    bool StartTasks();
    void LogStatistics();
    bool OpenTouchBus();
    bool OpenJadard(uint32_t speed_hz);
    uint16_t ProbeRxId();
    bool Touch();
    TouchRead ReadTouchReport(espp4_a::TouchReport& report);
    esp_err_t ReadJadard(uint32_t address, uint8_t* data, size_t size);
    static void IRAM_ATTR TouchInterrupt(void* context);
    bool RegisterInteraction();
    bool Pointers();
    void CancelPointers();
    bool PhysicalPointerBlocked() const {
        return pressed_ || button_down_ || (Carrier::kHasGamepad && gamepad_down_);
    }
    int64_t BeginSdPowerCycle();
    void MountSd(int64_t power_on_at_us);
    static void MapInternalStorage();
    bool StartRadio();
    void CompleteRadioStartup();
    void MountRequestedSd();
    bool WaitForRadio();
    void Loop();
    void FrameReady();
    void RasterLoop();
    void Input();
    void Key(pxadb::TestControlKey);
    void Status();
    void CollectCompletions();
    void WaitScan();
    bool PollScanoutLatch(bool wake_on_latch = false);
    void WaitScanoutLatch();
    void Submit(unsigned buffer, const pxa_esp_surface_frame_t& frame,
                espp4_a::ScanRows rows, bool defer_latch = false);
    bool PresentOpaqueSurface();
    void UpdateUiRenderMode();
    void ApplyBacklight();
    static bool IRAM_ATTR FrameComplete(esp_lcd_panel_handle_t, esp_lcd_dpi_panel_event_data_t*, void*);
#if CONFIG_ESP32P4_REV_MIN_FULL >= 300
    static bool IRAM_ATTR Vsync(esp_lcd_panel_handle_t, esp_lcd_dpi_panel_event_data_t*, void*);
#endif
    static void Flush(lv_display_t*, const lv_area_t*, uint8_t*);
    SemaphoreHandle_t mutex_ = nullptr, frame_done_ = nullptr;
    std::atomic<uint32_t> display_waiters_{0};
    StaticSemaphore_t frame_done_storage_{};
    const espp4_a_panel_profile_t* panel_profile_ = nullptr;
    esp_lcd_panel_handle_t panel_ = nullptr;
    i2c_master_bus_handle_t touch_bus_ = nullptr;
    i2c_master_dev_handle_t jadard_ = nullptr;
    esp_lcd_touch_handle_t touch_ = nullptr;
    esp_lcd_panel_io_handle_t touch_io_ = nullptr;
    uint8_t touch_slots_ = 0;
    bool touch_ready_ = false;
    std::atomic<uint32_t> touch_pending_{1}, touch_irq_count_{0}, touch_irq_observed_{0};
    espp4_a::TouchSchedule touch_schedule_;
    uint32_t touch_reads_ = 0, touch_errors_ = 0;
    uint32_t touch_success_ms_ = 0;
    espp4_a::TouchReport physical_{};
    RxTopPull top_pull_;
    esp_lv_decoder_handle_t decoder_ = nullptr;
    uint16_t* frames_[2]{};
    uint16_t* rotation_pixels_ = nullptr;
    std::atomic<uint8_t> rotation_{0};
    portMUX_TYPE scan_lock_ = portMUX_INITIALIZER_UNLOCKED;
    espp4_a::ScanoutClock scan_clock_;
#if CONFIG_ESP32P4_REV_MIN_FULL >= 300
    espp4_a::ScanTiming vsync_timing_;
#endif
    espp4_a::ScanoutBuffers scanout_;
    bool scan_wake_requested_ = false;
    int64_t latch_submitted_us_ = 0;
    struct Presentation {
        uint64_t frame_id, input_us;
        uint32_t raster_us, fence;
        unsigned buffer;
        bool capture;
    };
    std::array<Presentation, 4> pending_{};
    unsigned pending_head_ = 0, pending_count_ = 0;
    unsigned front_ = 0;
    uint64_t completed_ = 0, completed_us_ = 0;
    bool frame_valid_ = false, capture_refresh_ = false;
    bool restore_full_buffer_ = false;
    std::atomic<bool> backlight_ready_{false};
    unsigned missed_surfaces_ = 0, held_surfaces_ = 0;
    espp4_a::RotationEngine rotation_engine_;
    uint64_t compose_us_ = 0, rotation_us_ = 0;
    uint64_t acquire_us_ = 0, submit_us_ = 0, scan_wait_us_ = 0;
    uint64_t paint_started_us_ = 0, paint_us_ = 0;
    uint32_t painted_frames_ = 0;
    uint64_t ui_damage_pixels_ = 0;
    uint32_t ui_native_frames_ = 0;
    espp4_a::UiRenderMode ui_render_;
    uint32_t direct_frames_ = 0;
    uint32_t direct_native_frames_ = 0, direct_backdrop_frames_ = 0, native_blits_ = 0;
    uint32_t lvgl_revision_ = 0, painted_revision_ = UINT32_MAX;
    uint16_t backdrop_color_ = 0;
    bool backdrop_uniform_ = false;
    unsigned backdrop_ready_mask_ = 0;
    struct PicturePlacement {
        int32_t x, y;
        uint16_t width, height;
    } backdrop_picture_{};
    uintptr_t last_picture_pixels_ = 0;
    uint64_t last_picture_id_ = 0;
    int64_t last_picture_us_ = 0, alpha_deferred_until_ = 0;
    uint32_t alpha_deferred_ = 0;
    uint64_t lvgl_timer_us_ = 0, input_poll_us_ = 0;
    uint32_t ui_passes_ = 0, lvgl_timer_max_us_ = 0;
    uint32_t direct_acquire_misses_ = 0, direct_coverage_misses_ = 0;
    uint32_t composed_frames_ = 0, rotated_frames_ = 0;
    uint8_t compose_masks_ = 0, compose_guest_plane_ = 0, compose_system_plane_ = 0;
    std::array<uint16_t,PXA_BOARD_PERFORMANCE_OVERLAY_WIDTH*PXA_BOARD_PERFORMANCE_OVERLAY_HEIGHT> performance_pixels_{};
    std::atomic<uint32_t> light_state_{UINT32_MAX};
    lv_display_t* display_ = nullptr;
    lv_indev_t* pointers_[espp4_a::kTouchPointers]{};
    bool pressed_ = false, touch_blocked_ = false, button_down_ = false;
    [[no_unique_address]] Carrier carrier_;
    bool gamepad_down_ = false, suppress_key_release_ = false;
    bool install_input_blocked_ = false;
    uint32_t button_since_ = 0;
    std::atomic<bool> surface_dirty_{true}, wifi_ready_{false};
    TaskHandle_t ui_task_ = nullptr;
    TaskHandle_t raster_task_ = nullptr;
    std::atomic<bool> wifi_init_done_{false};
    int64_t radio_deadline_us_ = 0;
    int64_t sd_power_on_at_us_ = 0;
    enum class SdMount { Idle, Requested, Claimed };
    std::atomic<SdMount> sd_mount_{SdMount::Idle};
    bool screen_on_ = true, audio_ready_ = false;
    std::atomic<bool> wifi_enabled_{true};
    pxa_board_common::LedcBacklight light_;
    pxa_board_common::BootScreen boot_;
    Espp4Audio audio_;
    pxsys_standard_system_t* system_ = nullptr;
    pxsys_reference_lvgl_t* ui_ = nullptr;
    pxadb::PointerSamples<espp4_a::kTouchPointers> samples_;
    pxadb::TestControlTakeoverCallback takeover_ = nullptr;
    void* takeover_context_ = nullptr;
    void* runtime_stack_reserve_ = nullptr;
};

}  // namespace espp4_a

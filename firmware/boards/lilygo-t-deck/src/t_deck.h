// SPDX-License-Identifier: MIT
#pragma once

#include <pxa_board_common/selected.h>
#include "lilygo_t_deck_audio.h"
#include "lilygo_t_deck_backlight.h"
#include "lilygo_t_deck_battery.h"
#include "lilygo_t_deck_config.h"
#include "lilygo_t_deck_input.h"
#include "lilygo_t_deck_interaction.h"
#include "lilygo_t_deck_keyboard.h"
#include "lilygo_t_deck_navigation.h"
#include "lilygo_t_deck_rotation.h"
#include "lilygo_t_deck_refresh.h"
#include "lilygo_t_deck_surface.h"
#include "lilygo_t_deck_panel.h"
#include "lilygo_t_deck_touch.h"
#include "lilygo_t_deck_trackball.h"

#include <atomic>
#include <driver/i2c_master.h>
#include <esp_lcd_panel_io.h>
#include <esp_lv_decoder.h>
#include <freertos/semphr.h>
#include <freertos/queue.h>
#include <pxa/pxa_esp_surface.h>
#include <pxa/pxa_host.h>
#include <pxa_board_common/boot_screen.h>
#include <pxa_board_common/lcd_render_trace.h>
#include <pxadb/pxadb_service.h>
#include <pxadb_pointer_samples.h>

namespace lilygo_t_deck {
constexpr char kTag[] = "lilygo_t_deck";
// Present on core 1 while a decoder consumes the next packet on core 0. SPI submissions briefly outrank decoding, then wait on DMA.
constexpr UBaseType_t kPresentPriority = 5;
#if CONFIG_PXA_TDECK_LCD_FLIP_180
constexpr auto kRotation = LandscapeRotation::Deg90;
#else
constexpr auto kRotation = LandscapeRotation::Deg270;
#endif
constexpr auto kTouchRotation = kRotation;
constexpr char kPanelName[] = "ST7789 IPS";
static_assert(kControllerMask == PXA_HOST_CONTROLLER_BUTTON_MASK);
static_assert(X == PXA_HOST_CONTROLLER_X && R == PXA_HOST_CONTROLLER_R);

class TDeck {
public:
    bool Initialize();
    bool LockDisplay(uint32_t timeout_ms) {
        return display_mutex_ && xSemaphoreTakeRecursive(display_mutex_,
            timeout_ms ? pdMS_TO_TICKS(timeout_ms) : portMAX_DELAY) == pdTRUE;
    }
    void UnlockDisplay() { xSemaphoreGiveRecursive(display_mutex_); }
    void AttachSystem(pxsys_standard_system_t* system, pxsys_reference_lvgl_t* ui);
    void ShowInitialFrame();
    bool SetWifi(bool enabled);
    void SetVolume(uint8_t value);
    void SetBrightness(uint8_t value) { backlight_.SetPercent(value); ApplyBacklight(); }
    void SetIdleDim(bool enabled, uint8_t value) {
        backlight_.SetIdleDim(enabled, value); ApplyBacklight();
    }
    void ScreenOff() {
        screen_on_ = false;
        pxa_esp_surface_set_display_unlocked(false);
        (void)pxa_host_set_display_interactive(false);
        ApplyBacklight();
    }
    bool Capture(uint16_t* pixels, size_t count, pxadb::TestControlCaptureInfo* info = nullptr);
    bool ConfigureDiagnostics();
    lv_display_t* display() const { return display_; }
    bool WakeForGamepad() {
        if (screen_on_) return false;
        screen_on_ = true;
        ApplyBacklight();
        touch_blocked_ = touch_pressed_;
        CancelTouch();
        return true;
    }

private:
    bool InitializeDisplay();
    bool InitializeInput();
    bool RegisterInteraction();
    bool InitializeTouch();
    void PollTouch(uint32_t now);
    void CancelTouch();
    void WakeRemotePointers();
    bool CreateRemotePointer(uint8_t id);
    bool InitializeSd();
    bool InitializeWifi();
    void PollInput();
    void HandleKey(uint8_t key);
    void ReportController(uint32_t buttons, uint32_t now);
    void Back();
    lv_obj_t* NavigationScope() const;
    void PollPresentation();
    void RotateOutput(const uint16_t* source, size_t stride, uint16_t* output);
    bool DrawPerformanceOverlay(uint16_t* native);
    void SubmitFrames();
    uint8_t AcquireOutput();
    void QueueOutput(uint8_t index, bool content, const pxa_esp_surface_frame_t* frame = nullptr,
                     NativeWindow window = {});
    void PublishStatus();
    void ApplyBacklight() { backlight_.Apply(screen_on_ && frame_ready_.load()); }
    static void Flush(lv_display_t*, const lv_area_t*, uint8_t*);

    LilygoTDeckAudio audio_;
    LilygoTDeckBattery battery_;
    std::atomic<bool> audio_ready_{false}, wifi_ready_{false};
    std::atomic<bool> sntp_ready_{false};
    std::atomic<bool> wifi_enabled_{true};
    bool screen_on_ = true, swallow_until_release_ = false, backlight_started_ = false;
    LilygoTDeckBacklight backlight_;
    pxa_board_common::BootScreen boot_screen_;
    LilygoTDeckPanel panel_;
    i2c_master_bus_handle_t i2c_ = nullptr;
    esp_lcd_panel_io_handle_t io_ = nullptr;
    esp_lv_decoder_handle_t decoder_ = nullptr;
    SemaphoreHandle_t display_mutex_ = nullptr;
    lv_display_t* display_ = nullptr;
    uint16_t* frame_ = nullptr;
    pxa::board::LcdRenderTrace ui_trace_;
    pxa::board::LcdTransferTrace transfer_trace_;
    uint16_t* native_frames_[2]{};
    lv_area_t flush_damage_{};
    struct Output {
        uint8_t index; bool content;
        NativeWindow window;
        uint64_t frame_id, input_timestamp_us;
        uint32_t raster_ready_tick_us;
    };
    StaticQueue_t free_queue_storage_{}, ready_queue_storage_{};
    uint8_t free_items_[2]{}, ready_items_[2 * sizeof(Output)]{};
    QueueHandle_t free_outputs_ = nullptr, ready_outputs_ = nullptr;
    SemaphoreHandle_t dma_done_ = nullptr;
    std::atomic<uint32_t> pending_outputs_{0};
    std::atomic<int> completed_output_{-1};
    std::atomic<bool> frame_ready_{false};
    std::atomic<TaskHandle_t> ui_task_{nullptr};
    bool direct_active_ = false;
    std::atomic<bool> surface_dirty_{true};
    pxa_esp_surface_frame_t surface_{};
    bool surface_acquired_ = false;
    std::atomic<uint32_t> completed_frames_{0}, completed_us_low_{0};
    std::atomic<uint32_t> completed_content_frames_{0};
    RefreshTracker refresh_;
    uint32_t sampled_content_frames_ = 0, overlay_fps_ = UINT32_MAX;
    bool overlay_enabled_ = false;
    uint32_t flush_count_ = 0;
    static constexpr uint8_t kDebugPointers = 5;
    QueueHandle_t remote_keys_ = nullptr;
    lv_indev_t* remote_pointers_[kDebugPointers]{};
    pxadb::PointerSamples<kDebugPointers> remote_samples_;
    LilygoTDeckTouch touch_;
    LilygoTDeckKeyboard keyboard_;
    LilygoTDeckTrackball trackball_;
    bool touch_ready_ = false, touch_pressed_ = false, touch_blocked_ = false;
    bool touch_mode_ = false;
    uint32_t touch_tick_ = 0, touch_success_tick_ = 0, touch_fresh_tick_ = 0;
    TouchSlots touch_slots_;
    std::array<TouchPoint, 2> touch_points_{};
    lv_indev_t* touch_pointers_[2]{};
    pxadb::PointerSamples<2> touch_samples_;
    std::atomic<uint32_t> remote_pointer_wakes_{0};
    portMUX_TYPE remote_lock_ = portMUX_INITIALIZER_UNLOCKED;
    std::atomic<bool> physical_active_{false}, wake_requested_{false};
    // Bits 16/17 mark a diagnostic override and its connection state.
    std::atomic<uint32_t> remote_controller_{0};
    bool reported_connected_ = true;
    pxadb::TestControlTakeoverCallback takeover_ = nullptr;
    void* takeover_context_ = nullptr;
    uint32_t previous_raw_ = 0;
    pxsys_standard_system_t* system_ = nullptr;
    pxsys_reference_lvgl_t* ui_ = nullptr;
    Debouncer debounce_;
    ButtonPulses pulses_;
    TrackballSteps steps_[LilygoTDeckTrackball::kDirections];
    KeyNavigation navigation_;
    bool focus_mode_ = true, gamepad_consumed_ = false;
    uint32_t previous_delivered_ = 0;
    uint32_t report_tick_ = 0, reported_buttons_ = 0;
};


}  // namespace lilygo_t_deck

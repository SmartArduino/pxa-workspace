#pragma once

#include "pai_touch_audio.h"

#include <atomic>
#include <esp_adc/adc_oneshot.h>
#include <esp_lcd_panel_io.h>
#include <esp_lcd_panel_ops.h>
#include <esp_lcd_touch.h>
#include <esp_timer.h>
#include <lvgl.h>
#include <pxsys/reference_lvgl.h>
#include <pxadb/pxadb_service.h>
#include <pxa_board_common/boot_screen.h>

class AdcBatteryMonitor;
class AdcButton;
struct pxsys_standard_system;
typedef struct pxsys_standard_system pxsys_standard_system_t;
struct pxsys_reference_lvgl;
typedef struct pxsys_reference_lvgl pxsys_reference_lvgl_t;

class PaiTouchHardware {
public:
    bool Initialize();
    void AttachSystem(pxsys_standard_system_t* system,
                      pxsys_reference_lvgl_t* reference_ui);
    void SetWifiEnabled(bool enabled);
    void SetBrightness(uint8_t percent);
    void SetIdleDim(bool enabled, uint8_t percent);
    void AutoScreenOff();
    void SetVolume(uint8_t percent);
    void PublishStatus();
    void ShowInitialFrame();
    bool ConfigurePxadbControls();
    bool RequestPowerOff();
    bool SetDisplayRotation(uint8_t rotation);
    void DisplaySize(uint16_t* width, uint16_t* height) const;

    lv_display_t* display() const { return display_; }
    uint8_t brightness() const { return brightness_.load(); }
    uint8_t volume() const { return audio_.volume(); }
    bool PerformanceGet(pxsys_reference_performance_option_t option) const;
    bool PerformanceSet(pxsys_reference_performance_option_t option,
                        bool enabled);

    bool WakeScreenOnKeyPress();

private:
    /* The CST826 reports at most two simultaneous contacts. Each one gets a
     * dedicated LVGL pointer indev so the PXA bridge publishes a stable
     * pointer_id per finger instead of collapsing the report into one. */
    static constexpr int kTouchMaxPointers = 2;

    bool InitializeDisplay();
    bool InitializeTouch();
    bool RegisterInteraction();
    bool InitializeAdc();
    bool InitializeWifi();
    void InitializeButtons();
    void ScheduleStatusUpdate();
    void ApplyBacklight();
    void SetScreenEnabled(bool enabled);
    void ToggleScreen();
    void HandlePowerButtonPressDown();
    void HandlePowerButtonPressUp();
    void HandlePowerButtonLongPress();
    bool IsTouchInteractionRecent() const;
    void OnLockChanged(bool locked);
    void NavigateBack();
    void NavigateHome();
    void EnterWifiProvisioning();
    void PowerOff();
    void PollTouchController();
    bool RouteInjectedPointerDown();
    bool InjectPointer(uint8_t id, uint16_t x, uint16_t y, bool pressed);
    bool CancelInjectedPointer(uint8_t id);
    bool WaitForInjectedPointer(uint8_t id);
    bool RouteInjectedKey(pxadb::TestControlKey key);
    bool CaptureRgb565(uint16_t* pixels, size_t pixel_count,
                       bool after_present,
                       pxadb::TestControlCaptureInfo* info);
    static void TouchInterrupt(esp_lcd_touch_handle_t tp);
    static void ReadPhysicalPointer(lv_indev_t* indev, lv_indev_data_t* data);
    static void StatusTimer(void* context);
    static void StatusOnLvgl(void* context);

    esp_lcd_panel_io_handle_t panel_io_ = nullptr;
    esp_lcd_panel_handle_t panel_ = nullptr;
    lv_display_t* display_ = nullptr;
    bool parallel_rotation_ = false;
    std::atomic<uint8_t> display_rotation_{0};
    pxa_board_common::BootScreen boot_screen_;
    esp_lcd_touch_handle_t touch_ = nullptr;
    bool touch_ready_ = false;
    lv_indev_t* physical_pointers_[kTouchMaxPointers] = {};
    portMUX_TYPE touch_lock_ = portMUX_INITIALIZER_UNLOCKED;
    bool touch_slot_pressed_[kTouchMaxPointers] = {};
    bool touch_logged_pressed_[kTouchMaxPointers] = {};
    uint8_t touch_slot_id_[kTouchMaxPointers] = {};
    lv_point_t touch_slot_point_[kTouchMaxPointers] = {};
    int64_t touch_last_poll_us_ = 0;
    int64_t touch_last_report_us_ = 0;
    uint8_t touch_reported_points_ = 0;
    // Synthetic input borrows the existing contact slots; all three fields
    // are protected by touch_lock_. Physical input resumes after final read.
    bool injected_mode_ = false;
    bool rotation_touch_blocked_ = false;
    pxadb::TestControlTakeoverCallback input_takeover_ = nullptr;
    void* input_takeover_context_ = nullptr;
    uint8_t injected_pending_samples_ = 0;
    uint8_t injected_cancels_ = 0;
    std::atomic<bool> touch_irq_pending_{false};
    adc_oneshot_unit_handle_t adc_ = nullptr;
    AdcBatteryMonitor* battery_ = nullptr;
    AdcButton* power_button_ = nullptr;
    AdcButton* home_button_ = nullptr;
    AdcButton* volume_up_button_ = nullptr;
    AdcButton* volume_down_button_ = nullptr;
    pxsys_standard_system_t* system_ = nullptr;
    pxsys_reference_lvgl_t* reference_ui_ = nullptr;
    esp_timer_handle_t status_timer_ = nullptr;
    PaiTouchAudio audio_;
    std::atomic<uint8_t> brightness_{75};
    std::atomic<uint8_t> idle_dim_percent_{100};
    std::atomic<bool> screen_enabled_{true};
    std::atomic<bool> wifi_initialized_{false};
    std::atomic<bool> wifi_enabled_{true};
    std::atomic<bool> time_sync_initialized_{false};
    std::atomic<bool> status_update_pending_{false};
    std::atomic<int64_t> last_touch_activity_us_{0};
    int64_t power_button_pressed_at_us_ = 0;
    bool power_button_long_press_ = false;
    bool power_button_woke_screen_ = false;
    bool power_button_ignored_ = false;
    bool home_button_woke_screen_ = false;
    bool volume_up_woke_screen_ = false;
    bool volume_down_woke_screen_ = false;
};

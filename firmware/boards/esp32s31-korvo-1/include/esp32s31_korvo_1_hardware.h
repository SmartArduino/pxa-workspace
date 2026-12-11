#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>

#include <driver/i2c_master.h>
#include <driver/ppa.h>
#include <esp_adc/adc_oneshot.h>
#include <esp_timer.h>
#include <esp_lcd_panel_io.h>
#include <esp_lcd_panel_ops.h>
#include <esp_lcd_panel_rgb.h>
#include <esp_lcd_touch.h>
#include <esp_lv_decoder.h>
#include <freertos/semphr.h>
#include <lvgl.h>
#include <iot_button.h>
#include <pxadb/pxadb_service.h>
#include <pxadb_pointer_samples.h>
#include <pxa_board_common/boot_screen.h>

#include "esp32s31_korvo_1_audio.h"
#include "esp32s31_korvo_1_config.h"
#include "esp32s31_korvo_1_frame_damage.h"
#include "esp32s31_korvo_1_touch_state.h"
#include "korvo_navigation_key.h"

struct pxsys_standard_system;
typedef struct pxsys_standard_system pxsys_standard_system_t;
struct pxsys_reference_lvgl;
typedef struct pxsys_reference_lvgl pxsys_reference_lvgl_t;

class Esp32S31Korvo1Hardware {
public:
    bool Initialize();
    void ShowInitialFrame();
    void AttachSystem(pxsys_standard_system_t* system,
                      pxsys_reference_lvgl_t* reference_ui);
    void SetWifiEnabled(bool enabled);
    void SetVolume(uint8_t percent);
    uint8_t volume() const { return audio_.volume(); }
    lv_display_t* display() const { return display_; }
    /* Registers the PXADB diagnostics adapter: logical pointer injection and
     * final visible-frame capture. Called from the board port. */
    bool ConfigurePxadbControls();
    bool CaptureDisplayedRgb565(uint16_t* pixels, size_t pixel_count);

private:
    static constexpr int kTouchMaxPointers = CONFIG_ESP_LCD_TOUCH_MAX_POINTS;
    using FrameDamage = KorvoFrameDamage<KORVO_DISPLAY_WIDTH, KORVO_DISPLAY_HEIGHT>;

    bool InjectPointer(uint8_t id, uint16_t x, uint16_t y, bool pressed);
    bool CancelInjectedPointer(uint8_t id);
    bool RouteInjectedKey(pxadb::TestControlKey key);
    bool CaptureRgb565(uint16_t* pixels, size_t pixel_count, bool after_present,
                       pxadb::TestControlCaptureInfo* info);

    bool InitializeI2c();
    bool InitializeDisplay();
    void PrepareFrame();
    size_t FrameBufferIndex(const void* pixels) const;
    void CopyFrameBufferArea(const void* source, void* destination,
                             FrameDamage::Area area);
    void IncludeCacheRows(int first, int last);
    void CommitFrameDamage(size_t index);
    void RetryFrame();
    bool InitializeTouch();
    void PollTouchController();
    static void TouchReadCallback(lv_indev_t* indev, lv_indev_data_t* data);
    bool InitializeButtons();
    bool InitializeWifi();
    void AdjustVolume(int delta);
    bool QueueNavigation(KorvoNavigationAction action);
    void ScheduleStatusUpdate();
    void PublishStatus();
    void RecordRenderTime(uint32_t duration_us);
    void RecordDrawTime(uint32_t duration_us);
    void RecordPresentTime(uint32_t flush_us, uint32_t vsync_us,
                           bool vsync_ready);
    void RecordFrame(void);
    bool WaitForPendingFrame(uint32_t timeout_ms = 100);
    void AlignAfterDirectScanout(void* next_buffer, void* displayed_buffer);
    static void StatusTimer(void* context);
    static void StatusOnLvgl(void* context);
    static void OnDisplayEvent(lv_event_t* event);
    static void FlushDisplay(lv_display_t* display, const lv_area_t* area,
                             uint8_t* pixels);
    static bool OnFrameBufferComplete(
        esp_lcd_panel_handle_t panel,
        const esp_lcd_rgb_panel_event_data_t* event_data, void* context);
    static bool OnDirectScanoutTransition(bool entering, void* next_buffer,
                                          void* displayed_buffer,
                                          void* context);

    i2c_master_bus_handle_t i2c_bus_ = nullptr;
    esp_lcd_panel_handle_t panel_ = nullptr;
    esp_lcd_panel_io_handle_t touch_io_ = nullptr;
    esp_lcd_touch_handle_t touch_ = nullptr;
    lv_indev_t* touch_indevs_[kTouchMaxPointers] = {};
    pxadb::PointerSamples<kTouchMaxPointers> injected_touches_;
    portMUX_TYPE touch_lock_ = portMUX_INITIALIZER_UNLOCKED;
    KorvoTouchState<kTouchMaxPointers> touch_state_;
    int64_t touch_last_poll_us_ = 0;
    esp_lv_decoder_handle_t image_decoder_ = nullptr;
    lv_display_t* display_ = nullptr;
    pxa_board_common::BootScreen boot_screen_;
    bool boot_frame_visible_ = false;
    void* frame_buffers_[3] = {};
    lv_draw_buf_t draw_buffers_[3] = {};
    void* latest_frame_buffer_ = nullptr;
    std::array<FrameDamage, 3> stale_frames_{};
    FrameDamage rendered_damage_;
    int cache_first_row_ = KORVO_DISPLAY_HEIGHT;
    int cache_last_row_ = -1;
    bool retry_frame_ = false;
    bool performance_overlay_drawn_ = false;
    ppa_client_handle_t sync_ppa_client_ = nullptr;
    SemaphoreHandle_t frame_done_sem_ = nullptr;
    bool frame_switch_pending_ = false;
    uint64_t pending_composed_frame_id_ = 0;
    uint64_t pending_composed_input_timestamp_us_ = 0;
    uint32_t pending_composed_raster_ready_tick_us_ = 0;
    std::atomic<uint32_t> frame_done_us_low_{0};
    int64_t render_started_us_ = 0;
    int64_t perf_report_started_us_ = 0;
    uint32_t perf_frames_ = 0;
    uint32_t perf_render_count_ = 0;
    uint32_t perf_draw_count_ = 0;
    uint32_t perf_sync_ppa_count_ = 0;
    uint32_t perf_sync_cpu_count_ = 0;
    uint32_t perf_vsync_timeouts_ = 0;
#if PXA_KORVO_LVGL_DIAGNOSTICS
    uint32_t perf_draw_rects_ = 0;
    uint32_t perf_writeback_rows_ = 0;
    uint32_t perf_repair_bytes_ = 0;
#endif
    uint64_t perf_render_total_us_ = 0;
    uint64_t perf_draw_total_us_ = 0;
    uint64_t perf_sync_total_us_ = 0;
    uint64_t perf_flush_total_us_ = 0;
    uint64_t perf_vsync_total_us_ = 0;
    uint32_t perf_render_max_us_ = 0;
    uint32_t perf_draw_max_us_ = 0;
    uint32_t perf_sync_max_us_ = 0;
    uint32_t perf_flush_max_us_ = 0;
    uint32_t perf_vsync_max_us_ = 0;
    uint64_t perf_flushes_ = 0;
    bool draw_measured_ = false;
    adc_oneshot_unit_handle_t button_adc_ = nullptr;
    button_handle_t buttons_[4] = {};
    pxsys_standard_system_t* system_ = nullptr;
    pxsys_reference_lvgl_t* reference_ui_ = nullptr;
    esp_timer_handle_t status_timer_ = nullptr;
    std::atomic<bool> audio_initialized_{false};
    std::atomic<bool> wifi_initialized_{false};
    std::atomic<bool> wifi_enabled_{true};
    std::atomic<bool> time_sync_initialized_{false};
    std::atomic<bool> status_update_pending_{false};
    Esp32S31Korvo1Audio audio_;
};

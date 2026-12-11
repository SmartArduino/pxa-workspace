#pragma once

#include <pxa/pxa_esp_surface.h>

#include <atomic>
#include <cstddef>
#include <cstdint>

#include <driver/i2c_master.h>
#include <driver/ppa.h>
#include <esp_lcd_panel_io.h>
#include <esp_lcd_panel_ops.h>
#include <esp_lcd_touch.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/queue.h>
#include <freertos/task.h>
#include <iot_button.h>
#include <lvgl.h>
#include <pxsys/reference_lvgl.h>
#include <pxsys/standard_system.h>
#include <pxadb/pxadb_service.h>
#include <pxa_board_common/boot_screen.h>

#include "esp_mosaico_audio.h"
#include "esp_mosaico_battery.h"
#include "esp_mosaico_config.h"
#include "esp_mosaico_input.h"
#include "esp_mosaico_touch_events.h"
#include "esp_mosaico_touch_state.h"
#include "esp_mosaico_touch_slots.h"
#include "esp_mosaico_touch_queue.h"
#include "esp_mosaico_transfer.h"
#include "esp_mosaico_wake_touch.h"

class EspMosaicoHardware {
public:
    bool Initialize();
    void AttachSystem(pxsys_standard_system_t* system,
                      pxsys_reference_lvgl_t* reference_ui);
    void ShowInitialFrame();
    bool SetWifiEnabled(bool enabled);
    bool SetVolume(uint8_t percent);
    bool SetBrightness(uint8_t percent);
    void SetIdleDim(bool enabled, uint8_t percent);
    void IdleScreenOff();
    bool WakeForGamepad() {
        if (panel_on_) return false;
        wake_pending_ = true;
        return true;
    }
    bool CaptureDisplayedRgb565(uint16_t* pixels, size_t pixel_count);
    bool ConfigurePxadbControls();
    bool SetDisplayRotation(uint8_t rotation);
    lv_display_t* display() const { return display_; }

private:
    bool DetectHardware();
    bool InitializeUsb();
    bool InitializePower();
    bool InitializeI2c();
    bool InitializeDisplay();
    void ShowBootFrame();
    void WakePanel();
    bool InitializeTe();
    bool WaitForTe(lv_area_t* area, bool packed, bool direct_ui_rows);
    static void OnTe(void* context);
    bool InitializeTouch();
    bool InitializeButton();
    bool InitializeBootButton();
    bool InitializeWifi();
    void UpdateInteractivity();
    void ProcessControls();
    static constexpr int8_t kUsbDownloadAction = 2;
    bool RequestPowerAction(int8_t action);
    bool QuiesceDisplayForRestart();
    void PerformPowerAction();
    void PollBattery(uint32_t now_ms);
    bool ApplyBrightness();
    bool WaitForTransfer(TickType_t timeout);
    void WaitForFlush();
    void WaitForUiSnapshot();
    void UpdateUiDrawBuffer();
    bool UiUsesTiles() const;
    void CopyUiTile(const lv_area_t& area, const uint8_t* pixels, uint32_t stride);
    void FinishUiTiles();
    bool QueuePresent(const lv_area_t& area, uint64_t timestamp,
                      uint64_t frame_id = 0, uint32_t raster_ready_tick_us = 0);
    static void FlushTask(void* context);
    bool PresentDirectFrame();
    bool PresentRetainedRegion();
    bool retained_region_valid_ = false;
    lv_area_t retained_region_{};
    bool TransferArea(const lv_area_t& area, const uint8_t* pixels,
                       uint32_t stride_bytes, bool last,
                       const char* source, uint64_t frame_id, bool ui_refresh);
    bool RouteInjectedPointerDown();
    bool InjectPointer(uint8_t id, uint16_t x, uint16_t y, bool pressed);
    bool CancelInjectedPointer(uint8_t id);
    bool RouteInjectedKey(pxadb::TestControlKey key);
    bool CaptureRgb565(uint16_t* pixels, size_t pixel_count, bool after_present,
                        pxadb::TestControlCaptureInfo* info);
    void PublishStatus();
    void PublishDiagnostics();
    static void PollTouch(void* context);
    static void ReadTouch(lv_indev_t* input, lv_indev_data_t* data);
    static void FlushDisplay(lv_display_t* display, const lv_area_t* area,
                             uint8_t* pixels);
    static void RoundDisplayArea(lv_area_t* area);
    static bool OnColorTransferDone(esp_lcd_panel_io_handle_t io,
                                    esp_lcd_panel_io_event_data_t* event,
                                    void* context);

    std::optional<mosaico_board::HardwareConfig> hardware_;
    uint16_t hardware_revision_ = 0;
    bool usb_console_ready_ = false;
    i2c_master_bus_handle_t i2c_bus_ = nullptr;
    i2c_master_dev_handle_t battery_device_ = nullptr;
    EspMosaicoBattery battery_;
    esp_lcd_panel_io_handle_t panel_io_ = nullptr;
    esp_lcd_panel_handle_t panel_ = nullptr;
    esp_lcd_panel_io_handle_t touch_io_ = nullptr;
    esp_lcd_touch_handle_t touch_ = nullptr;
    lv_indev_t* touch_input_ = nullptr;
    struct TouchInputContext {
        EspMosaicoHardware* owner;
        size_t slot;
    };
    TouchInputContext touch_contexts_[2] = {{this, 0}, {this, 1}};
    lv_indev_t* secondary_touch_input_ = nullptr;
    pxadb::TestControlTakeoverCallback input_takeover_ = nullptr;
    void* input_takeover_context_ = nullptr;
    TaskHandle_t touch_task_ = nullptr;
    portMUX_TYPE touch_lock_ = portMUX_INITIALIZER_UNLOCKED;
    EspMosaicoTouchState touch_state_;
    EspMosaicoTouchEvents touch_events_;
    EspMosaicoInput input_;
    std::atomic<uint32_t> touch_reads_{0};
    std::atomic<uint32_t> touch_reports_{0};
    std::atomic<uint32_t> touch_errors_{0};
    std::atomic<int> touch_last_status_{ESP_OK};
    button_handle_t button_ = nullptr;
    button_handle_t boot_button_ = nullptr;
    lv_display_t* display_ = nullptr;
    lv_draw_buf_t* compact_ui_buffers_[2] = {};
    lv_draw_buf_t retained_ui_buffer_ = {};
    std::atomic<uint8_t*> retained_ui_pixels_{nullptr}; // Also sampled by board diagnostics.
    bool retained_ui_attempted_ = false;
    int64_t scroll_buffer_until_us_ = 0; // Accessed under the LVGL lock.
    bool compact_ui_auto_stride_ = false;
    std::atomic<uint8_t> display_rotation_{0};
    uint16_t* rotation_pixels_ = nullptr;
    ppa_client_handle_t rotation_ppa_ = nullptr;
    pxsys_standard_system_t* system_ = nullptr;
    pxsys_reference_lvgl_t* reference_ui_ = nullptr;
    SemaphoreHandle_t transfer_done_ = nullptr;
    std::atomic<uint32_t> direct_dma_transfers_{0};
    std::atomic<uint32_t> staged_dma_transfers_{0};
    std::atomic<uint32_t> damage_scan_us_{0};
    std::atomic<uint32_t> partial_frames_{0};
    std::atomic<uint32_t> identical_frames_{0};
    std::atomic<uint32_t> last_transfer_pixels_{0};
    SemaphoreHandle_t te_ready_ = nullptr;
    std::atomic<uint32_t> te_edges_{0};
    std::atomic<uint32_t> te_timestamp_us_{0};
    std::atomic<uint32_t> te_rise_us_{0};
    std::atomic<uint32_t> te_blank_us_{0};
    std::atomic<uint32_t> te_period_us_{0};
    std::atomic<uint32_t> te_timeouts_{0};
    std::atomic<uint32_t> te_queued_edges_{0};
    uint32_t te_consumed_us_ = 0; // Serialized by panel_mutex_.
    uint8_t queued_row_recovery_ = 0; // Owned by the transfer worker.
    std::atomic<uint32_t> te_late_starts_{0};
    int64_t te_retry_us_ = 0;
    int64_t scan_deadline_us_ = 0; // Serialized by panel_mutex_.
    SemaphoreHandle_t present_available_ = nullptr;
    SemaphoreHandle_t panel_mutex_ = nullptr;
    enum class FlushKind : uint8_t { Frame, Identical, UiSnapshot, Composited, Rotated };
    struct FlushRequest {
        lv_area_t area;
        uint64_t timestamp;
        union {
            uint64_t frame_id;
            struct { const uint8_t* pixels; TaskHandle_t waiter; } ui;
        };
        uint32_t raster_ready_tick_us;
        FlushKind kind;
    };
    // The discriminator occupies the former padding; queue and object capacity
    // stay unchanged on this 32-bit board.
    static_assert(sizeof(FlushRequest) == 40);
    enum class UiFrameState : uint8_t { Current, Copying, RestoreRequired };
    bool PrepareDirectFrame(FlushRequest* request);
    bool SubmitPrepared(const FlushRequest& request);
    void RestoreLogicalScanout();
    void RecordCompletedFrame(const char* source_name, uint64_t frame_id,
                              uint64_t timestamp_us);
    bool rotated_snapshot_ = false;
    bool rotation_full_ = false;
    bool rotation_limited_ = false;
    bool flush_direct_checked_ = false;
    bool flush_surface_visible_ = false;
    bool flush_direct_ready_ = false;
    FlushRequest flush_direct_request_ = {};
    bool tile_owns_scanout_ = false;
    pxa_esp_surface_frame_t tile_frame_ = {};
    lv_area_t tile_surface_area_ = {};
    int32_t tile_next_row_ = -1;
    QueueHandle_t flush_queue_ = nullptr;
    TaskHandle_t flush_task_ = nullptr;
    std::atomic<bool> redraw_pending_{false};
    uint8_t* transfer_pixels_[2] = {};
    bool transfer_pending_ = false;
    std::atomic<uint32_t> transfer_errors_{0};
    std::atomic<uint32_t> completed_frames_{0};
    std::atomic<uint32_t> direct_frames_{0};
    uint32_t diagnostics_logged_frames_ = 0;
    uint64_t displayed_frame_id_ = 0;
    uint64_t displayed_timestamp_us_ = 0;
    const char* displayed_source_ = "lvgl-composited";
    bool refresh_failed_ = false;
    bool displayed_frame_initialized_ = false;
    int64_t diagnostics_logged_us_ = 0;
    uint8_t* present_pixels_ = nullptr;
    uint8_t* scanout_pixels_ = nullptr; // Immutable while the worker owns it.
    std::atomic<UiFrameState> ui_frame_state_{UiFrameState::Current};
    mosaico_board::RefreshRegion pending_region_; // Only with the display lock held.
    bool compose_failed_ = false;
    int64_t refresh_started_us_ = 0;
    uint32_t refresh_wait_us_ = 0; // Only with the display lock held.
    std::atomic<uint32_t> render_duration_us_{0};
    std::atomic<uint32_t> render_max_us_{0};
    std::atomic<uint32_t> present_wait_us_{0};
    std::atomic<uint32_t> direct_raster_us_{0};
    std::atomic<uint32_t> direct_compose_us_{0};
    std::atomic<uint32_t> direct_ppa_frames_{0};
    std::atomic<uint32_t> direct_cpu_frames_{0};
    std::atomic<uint32_t> direct_alpha_frames_{0};
    std::atomic<uint32_t> snapshot_us_{0};
    std::atomic<uint32_t> te_wait_us_{0};
    std::atomic<uint32_t> transfer_duration_us_{0};
    std::atomic<uint32_t> transfer_max_us_{0};
    std::atomic<uint32_t> scan_overruns_{0};
    std::atomic<uint32_t> compact_transfers_{0};
    std::atomic<bool> compact_te_enabled_{true};
    bool displayed_frame_valid_ = false;
    std::atomic<bool> panel_on_{false};
    std::atomic<bool> wake_pending_{false};
    MosaicoWakeTouch wake_touch_;
    pxa_board_common::BootScreen boot_screen_;
    bool audio_initialized_ = false;
    bool wifi_initialized_ = false;
    std::atomic<bool> time_sync_initialized_{false};
    std::atomic<bool> wifi_enabled_{true};
    std::atomic<uint8_t> brightness_{80};
    std::atomic<bool> idle_dim_enabled_{false};
    std::atomic<uint8_t> idle_dim_percent_{20};
    std::atomic<bool> home_pending_{false};
    std::atomic<bool> back_pending_{false};
    std::atomic<bool> boot_pending_{false};
    std::atomic<bool> provisioning_pending_{false};
    std::atomic<bool> power_menu_pending_{false};
    std::atomic<int8_t> power_action_{-1};
    EspMosaicoAudio audio_;
};

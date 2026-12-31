// SPDX-License-Identifier: Apache-2.0
// M5Stack Tab5. The display pipeline is the ESPP4-A port's. Board wiring
// follows the vendor's published sources and Espressif's BSP; it has not
// yet been verified on hardware.
#include <pxa_board_common/selected.h>
#include "m5stack_tab5_panel.h"
#include "m5stack_tab5_audio.h"
#include "m5stack_tab5_pixels.h"
#include "m5stack_tab5_sd.h"
#include "m5stack_tab5_pins.h"
#include "m5stack_tab5_power.h"
#include "m5stack_tab5_images.h"
#include "m5stack_tab5_surface.h"
#include "m5stack_tab5_scanout.h"
#include "m5stack_tab5_rotation.h"
#include "m5stack_tab5_touch.h"
#include "m5stack_tab5_ui_render.h"
#include <algorithm>
#include <array>
#include <cstdlib>
#include <atomic>
#include <cstring>
#include <driver/gpio.h>
#include <driver/i2c_master.h>
#include <driver/ledc.h>
#include <driver/sdmmc_host.h>
#include <esp_heap_caps.h>
#include <esp_app_desc.h>
#include <esp_attr.h>
#include <esp_hosted.h>
#include <esp_lcd_mipi_dsi.h>
#include <esp_lcd_touch_st7123.h>
#include <esp_log.h>
#include <soc/rtc.h>
#include <esp_lv_decoder.h>
#include <esp_netif_sntp.h>
#include <esp_timer.h>
#include <esp_vfs_fat.h>
#include <esp_wifi.h>
#include <freertos/idf_additions.h>
#include <pxa/pxa_host.h>
#include <pxa/pxa_debug_install.h>
#include <pxa/pxa_host_interaction.h>
#include <pxa/display_rotation.h>
#include <pxa_board_common/boot_screen.h>
#include <pxa_board_common/ledc_backlight.h>
#include <pxa_board_common/sd_volume.h>
#include <pxadb/pxadb_service.h>
#include <pxadb_pointer_samples.h>
#include <pxa_wifi/manager.h>
#include <sd_pwr_ctrl_by_on_chip_ldo.h>


extern "C" BaseType_t __real_xTaskCreatePinnedToCore(TaskFunction_t, const char*, uint32_t,
    void*, UBaseType_t, TaskHandle_t*, BaseType_t);
namespace {
// Keep the scheduler's initial main/idle stack writes at 200 MHz. On the
// ESPP4-A's P4 v3, starting those writes at 400 MHz can fault in valid
// internal SRAM; this board runs the same silicon at the same clock.
// Restore the configured clock before any board peripherals start.
// This flag is owned by pre-scheduler startup and then by the main task.
bool bootstrap_clock_active = false;
bool SetCpuClock(unsigned mhz) {
    rtc_cpu_freq_config_t clock;
    if (!rtc_clk_cpu_freq_mhz_to_config(mhz, &clock)) return false;
    rtc_clk_cpu_freq_set_config(&clock);
    return true;
}
}
extern "C" BaseType_t __wrap_xTaskCreatePinnedToCore(TaskFunction_t entry, const char* name,
    uint32_t bytes, void* context, UBaseType_t priority, TaskHandle_t* task, BaseType_t core) {
    if (CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ == 400 && name && std::strcmp(name, "main") == 0 &&
        xTaskGetSchedulerState() == taskSCHEDULER_NOT_STARTED) {
        if (!SetCpuClock(200)) return pdFAIL;
        bootstrap_clock_active = true;
    }
    return __real_xTaskCreatePinnedToCore(entry, name, bytes, context, priority, task, core);
}

namespace {
constexpr char kTag[] = "m5stack_tab5";
constexpr auto kTouchIrq = gpio_num_t(PXA_TAB5_TOUCH_IRQ_GPIO);
// Presentation raises the UI task for one frame. Its current priority can be
// one it inherited through the display mutex, so restore this value instead.
constexpr UBaseType_t kUiTaskPriority = 4;
class Board {
public:
    bool Initialize();
    bool Lock(uint32_t ms) {
        return mutex_ && xSemaphoreTakeRecursive(mutex_, ms ? pdMS_TO_TICKS(ms) : portMAX_DELAY) == pdTRUE;
    }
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
    bool Touch();
    bool ReadTouchReport(m5stack_tab5::TouchReport& report);
    esp_err_t ReadGt911(uint16_t reg, uint8_t* data, size_t size);
    static void IRAM_ATTR TouchInterrupt(void* context);
    bool RegisterInteraction();
    bool Pointers();
    void CancelPointers();
    bool PhysicalPointerBlocked() const { return pressed_; }
    void MountSd();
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
                m5stack_tab5::ScanRows rows, bool defer_latch = false);
    bool PresentOpaqueSurface();
    void UpdateUiRenderMode();
    void ApplyBacklight();
    static bool IRAM_ATTR FrameComplete(esp_lcd_panel_handle_t, esp_lcd_dpi_panel_event_data_t*, void*);
#if CONFIG_ESP32P4_REV_MIN_FULL >= 300
    static bool IRAM_ATTR Vsync(esp_lcd_panel_handle_t, esp_lcd_dpi_panel_event_data_t*, void*);
#endif
    static void Flush(lv_display_t*, const lv_area_t*, uint8_t*);
    SemaphoreHandle_t mutex_ = nullptr, frame_done_ = nullptr;
    StaticSemaphore_t frame_done_storage_{};
    const m5stack_tab5_panel_profile_t* panel_profile_ = nullptr;
    esp_lcd_panel_handle_t panel_ = nullptr;
    i2c_master_dev_handle_t gt911_ = nullptr;
    uint8_t gt911_address_ = 0;
    // The GT911's last report in panel coordinates.
    m5stack_tab5::TouchReport gt911_report_{};
    esp_lcd_touch_handle_t touch_ = nullptr;
    esp_lcd_panel_io_handle_t touch_io_ = nullptr;
    uint8_t touch_slots_ = 0;
    bool touch_ready_ = false;
    std::atomic<uint32_t> touch_pending_{1}, touch_irq_count_{0}, touch_irq_observed_{0};
    m5stack_tab5::TouchSchedule touch_schedule_;
    uint32_t touch_reads_ = 0, touch_errors_ = 0;
    uint32_t touch_success_ms_ = 0;
    m5stack_tab5::TouchReport physical_{};
    esp_lv_decoder_handle_t decoder_ = nullptr;
    uint16_t* frames_[2]{};
    uint16_t* rotation_pixels_ = nullptr;
    std::atomic<uint8_t> rotation_{0};
    portMUX_TYPE scan_lock_ = portMUX_INITIALIZER_UNLOCKED;
    m5stack_tab5::ScanoutClock scan_clock_;
#if CONFIG_ESP32P4_REV_MIN_FULL >= 300
    m5stack_tab5::ScanTiming vsync_timing_;
#endif
    m5stack_tab5::ScanoutBuffers scanout_;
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
    m5stack_tab5::RotationEngine rotation_engine_;
    uint64_t compose_us_ = 0, rotation_us_ = 0;
    uint64_t acquire_us_ = 0, submit_us_ = 0, scan_wait_us_ = 0;
    uint64_t paint_started_us_ = 0, paint_us_ = 0;
    uint32_t painted_frames_ = 0;
    uint64_t ui_damage_pixels_ = 0;
    uint32_t ui_native_frames_ = 0;
    m5stack_tab5::UiRenderMode ui_render_;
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
    lv_indev_t* pointers_[m5stack_tab5::kTouchPointers]{};
    bool pressed_ = false, touch_blocked_ = false;
    bool install_input_blocked_ = false;
    std::atomic<bool> surface_dirty_{true}, wifi_ready_{false};
    TaskHandle_t ui_task_ = nullptr;
    TaskHandle_t raster_task_ = nullptr;
    std::atomic<bool> wifi_init_done_{false};
    int64_t radio_deadline_us_ = 0;
    enum class SdMount { Idle, Requested, Claimed };
    std::atomic<SdMount> sd_mount_{SdMount::Idle};
    bool screen_on_ = true, audio_ready_ = false;
    std::atomic<bool> wifi_enabled_{true};
    pxa_board_common::LedcBacklight light_;
    pxa_board_common::BootScreen boot_;
    Tab5Power power_;
    Tab5Audio audio_;
    pxsys_standard_system_t* system_ = nullptr;
    pxsys_reference_lvgl_t* ui_ = nullptr;
    pxadb::PointerSamples<m5stack_tab5::kTouchPointers> samples_;
    pxadb::TestControlTakeoverCallback takeover_ = nullptr;
    void* takeover_context_ = nullptr;
    void* runtime_stack_reserve_ = nullptr;
};

bool Board::Initialize() {
    const bool restore_clock = bootstrap_clock_active;
    if (restore_clock) {
        if (!SetCpuClock(CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ)) return false;
        bootstrap_clock_active = false;
    }
    // Keep one contiguous internal block through display/audio/radio setup.
    // PXADB needs its own 20 KiB stack before the 32 KiB runtime is created.
    runtime_stack_reserve_ = heap_caps_malloc(40 * 1024, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!runtime_stack_reserve_) return false;
    if (restore_clock) {
        rtc_cpu_freq_config_t clock;
        rtc_clk_cpu_freq_get_config(&clock);
        if (clock.freq_mhz != CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ) return false;
        ESP_LOGI(kTag, "CPU clock: startup=200 MHz, runtime=%u MHz", unsigned(clock.freq_mhz));
    }
    // Rails, resets and the charger are behind the IO expanders. The radio
    // supply comes up here, so the coprocessor has booted by StartRadio().
    if (!power_.Initialize()) return false;
    mutex_ = xSemaphoreCreateRecursiveMutex();
    // The DMA ISR must access this queue while Flash/PSRAM caches are disabled.
    frame_done_ = xSemaphoreCreateCountingStatic(3, 0, &frame_done_storage_);
    if (!mutex_ || !frame_done_) return false;
    const ledc_timer_config_t timer = {.speed_mode = LEDC_LOW_SPEED_MODE,
        .duty_resolution = LEDC_TIMER_10_BIT, .timer_num = LEDC_TIMER_0,
        .freq_hz = 5000, .clk_cfg = LEDC_AUTO_CLK};
    const ledc_channel_config_t channel = {.gpio_num = PXA_TAB5_BACKLIGHT_GPIO, .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel = LEDC_CHANNEL_0, .timer_sel = LEDC_TIMER_0, .duty = 0};
    if (ledc_timer_config(&timer) != ESP_OK || ledc_channel_config(&channel) != ESP_OK) return false;
    light_.Configure(LEDC_CHANNEL_0);
    const auto variant = power_.ReleaseResetsAndDetect(&gt911_address_);
    if (m5stack_tab5_panel_create(variant, &panel_profile_, &panel_) != ESP_OK ||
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
    m5stack_tab5_init_frame_copy();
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
    if (esp_lv_decoder_init(&decoder_) != ESP_OK || !Tab5InitializeJpegImages(decoder_)) return false;
    boot_.Show(display_);
    InitialFrame();
    if (!StartRadio()) return false;
    touch_ready_ = Touch();
    if (!touch_ready_) ESP_LOGW(kTag, "Touch unavailable; PXADB input remains available");
    if (!Pointers()) return false;
    audio_ready_ = audio_.Initialize(power_.bus(), &power_);
    if (!audio_ready_) ESP_LOGW(kTag, "Audio unavailable");
#if PXA_TAB5_PPA_FILL
    pxa_esp_surface_set_fill_bands_callback(m5stack_tab5_fill_bands, nullptr);
#endif
#if CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM
    if (xTaskCreatePinnedToCoreWithCaps([](void* context) { static_cast<Board*>(context)->RasterLoop(); },
        "tab5_raster", 8192, this, 3, &raster_task_, 0, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
        raster_task_ = nullptr;
        ESP_LOGW(kTag, "Raster task unavailable; rendering on the UI task");
    }
#endif
    pxa_esp_surface_set_frame_ready_callback([](void* context) {
        static_cast<Board*>(context)->FrameReady();
    }, this);
    if (xTaskCreatePinnedToCore([](void* c) { static_cast<Board*>(c)->Loop(); },
        // Nested native-widget redraws (for example Sibo's learning pages)
        // exceed 9 KiB in LVGL's style/event traversal.
        "tab5_ui", 16384, this, kUiTaskPriority, &ui_task_, 0) != pdPASS) return false;
    if (raster_task_) {
        pxa_esp_surface_set_raster_ready_callback([](void* context) {
            xTaskNotifyGive(static_cast<Board*>(context)->raster_task_);
        }, this);
    }
    ESP_LOGI(kTag, "%s: %s %ux%u DSI 2 x %u Mbps",
             PXA_TAB5_MODEL, panel_profile_->name, unsigned(Width()), unsigned(Height()),
             unsigned(panel_profile_->lane_mbps));
    if (touch_ready_ && !RegisterInteraction())
        ESP_LOGW(kTag, "Physical input description unavailable");
    return true;
}

bool Board::StartRadio() {
    radio_deadline_us_ = esp_timer_get_time() + 8000000;
    return xTaskCreate([](void* c) {
        auto* b = static_cast<Board*>(c);
        pxa_wifi::Config config; config.ssid_prefix = PXA_TAB5_WIFI_PREFIX;
        b->wifi_enabled_ = pxa_board_wifi_get_enabled();
        // ESP-Hosted's own start before app_main is disabled: the ESP32-C6 has
        // no supply until the IO expander is programmed. Without an answer
        // from the coprocessor, leave Wi-Fi off instead of blocking in its
        // driver.
        int hosted = esp_hosted_init();
        if (hosted == 0) hosted = esp_hosted_connect_to_slave();
        if (hosted != 0) {
            ESP_LOGW(kTag, "ESP32-C6 not reachable over SDIO (%d); Wi-Fi unavailable", hosted);
        } else if (pxa_wifi::Manager::GetInstance().Initialize(config)) {
            esp_sntp_config_t clock = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
            clock.wait_for_sync = false;
            (void)esp_netif_sntp_init(&clock);
            if (b->wifi_enabled_) pxa_wifi::Manager::GetInstance().StartStation();
            b->wifi_ready_ = true;
        }
        b->CompleteRadioStartup();
        ESP_LOGI(kTag, "Radio startup finished at %lu ms",
                 static_cast<unsigned long>(esp_log_timestamp()));
        vTaskDelete(nullptr);
    }, "tab5_wifi", 8192, this, 2, nullptr) == pdPASS;
}

bool Board::WaitForRadio() {
    while (!wifi_init_done_.load(std::memory_order_acquire) &&
           esp_timer_get_time() < radio_deadline_us_)
        vTaskDelay(pdMS_TO_TICKS(10));
    return wifi_init_done_.load(std::memory_order_acquire);
}

void Board::CompleteRadioStartup() {
    wifi_init_done_.store(true);
    MountRequestedSd();
}

void Board::MountRequestedSd() {
    // The two boot tasks can meet on either side of the radio deadline.
    SdMount expected = SdMount::Requested;
    if (wifi_init_done_.load() && sd_mount_.compare_exchange_strong(expected, SdMount::Claimed))
        MountSd();
}

void Board::PrepareCatalogStorage() {
    if (!WaitForRadio()) ESP_LOGI(kTag, "Waiting for radio before mounting TF");
    SdMount expected = SdMount::Idle;
    if (sd_mount_.compare_exchange_strong(expected, SdMount::Requested)) MountRequestedSd();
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
        m5stack_tab5::UniformBackdrop(frame, output, width, height, b->backdrop_color_);
    if (b->backdrop_uniform_)
        b->backdrop_picture_ = {frame.x, frame.y, frame.width, frame.height};
    if (acquired) m5stack_tab5::Compose(frame, output, 0, 0, width, height, width, width, height);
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
                   m5stack_tab5::ScanRows rows, bool defer_latch) {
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
    const bool covers_display = m5stack_tab5::CoversDisplayOpaque(frame, width, height);
    const bool buffered_surface = frame.flags &
        (PXA_SURFACE_FLAG_GUEST_MAPPED | PXA_SURFACE_FLAG_HOST_PRODUCED);
    const auto& backdrop = backdrop_picture_;
    const bool same_backdrop = backdrop_uniform_ && backdrop.x == frame.x && backdrop.y == frame.y &&
        backdrop.width == frame.width && backdrop.height == frame.height;
    if (!covers_display && (!same_backdrop || !m5stack_tab5::CanComposeOnBackdrop(frame))) {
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
        m5stack_tab5::KeepsOpaqueBackdrop(frame, width, height);
    m5stack_tab5::ScanRows scan_rows{0, Height()};
    if (clean_backdrop && (backdrop_ready_mask_ & backdrop_bit) &&
        frame.x == 0 && frame.width == width && frame.height <= height) {
        const int top = frame.y ? frame.y : (height - frame.height) / 2;
        if (top >= 0 && top <= height - frame.height)
            scan_rows = {top, top + frame.height};
    }
    if (!covers_display) {
        if (!(clean_backdrop && (backdrop_ready_mask_ & backdrop_bit)) &&
            !m5stack_tab5::FillOpaqueBackdrop(frame, output, width, height, backdrop_color_)) {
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
    static_assert(kUiTaskPriority < presentation_priority);
    const bool direct_rotation=rotation && m5stack_tab5::CanRotateSurfaceDirect(frame,width,height);
    const bool native_candidate = frame.native_draw && !perf_overlay &&
        m5stack_tab5::CanRotateSurfaceDirect(frame,width,height);
    const bool dma_path = native_candidate || !rotation || (direct_rotation && rotation_engine_.HardwareActive());
    const bool expedite = dma_path && buffered_surface;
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
        if (expedite) vTaskPrioritySet(nullptr, kUiTaskPriority);
        return false;
    }
    if (!native && !direct_rotation) m5stack_tab5::Compose(frame, output, 0, 0, width, height, width, width, height);
    if (!direct_rotation && perf_overlay)
        pxa_board_performance_draw_rgb565(output, width, height, width,
            0, 0, width, height, false);
    const int64_t composed = esp_timer_get_time();
    compose_us_ += composed - acquired; ++composed_frames_;
    if (rotation && !native) {
        rotation_engine_.Rotate(direct_rotation ? reinterpret_cast<const uint16_t*>(frame.pixels) : output,
            frames_[next], Width(), Height(), rotation);
        if (direct_rotation && perf_overlay) {
            const int left=(width-PXA_BOARD_PERFORMANCE_OVERLAY_WIDTH)/2;
            pxa_board_performance_draw_rgb565(performance_pixels_.data(),width,height,
                PXA_BOARD_PERFORMANCE_OVERLAY_WIDTH,left,0,PXA_BOARD_PERFORMANCE_OVERLAY_WIDTH,
                PXA_BOARD_PERFORMANCE_OVERLAY_HEIGHT,false);
            m5stack_tab5::OverlayRgb565RectToNative(performance_pixels_.data(),frames_[next],left,0,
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
    if (expedite) vTaskPrioritySet(nullptr, kUiTaskPriority);
    return true;
}

void Board::UpdateUiRenderMode() {
    const bool direct = ui_render_.Desired(PXA_TAB5_NATIVE_UI_DIRECT,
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

// Published once before Host/PXADB; no injected-input capability is inferred.
bool Board::RegisterInteraction() {
    if (!touch_ready_) return false;
    unsigned contacts = 0;
    // Physical contact0 must have a route; a hole cannot count as a contact.
    for (auto* pointer : pointers_) {
        if (!pointer) break;
        ++contacts;
    }
    contacts = std::min<unsigned>(contacts, touch_slots_);
    if (!contacts) return false;
    const auto* app = esp_app_get_description();
    if (!app || !app->project_name[0] || !app->version[0] ||
        !std::memchr(app->project_name, 0, sizeof(app->project_name)) ||
        !std::memchr(app->version, 0, sizeof(app->version))) return false;
    uint8_t any = 0, common = 0xff;
    for (const auto byte : app->app_elf_sha256) { any |= byte; common &= byte; }
    if (!any || common == 0xff) return false;
    static const std::array<char, 65> build_id = [app] {
        std::array<char, 65> text{};
        static constexpr char hex[] = "0123456789abcdef";
        for (size_t i = 0; i < sizeof(app->app_elf_sha256); ++i) {
            text[i * 2] = hex[app->app_elf_sha256[i] >> 4];
            text[i * 2 + 1] = hex[app->app_elf_sha256[i] & 15];
        }
        return text;
    }();
    static const pxa_interaction_control_t controls[] = {{"touchscreen", "触摸屏"}};
    static const pxa_interaction_binding_t bindings[] = {
        {"tap", "touchscreen", PXA_INTERACTION_TAP, 0, -1}};
    static const pxa_interaction_mode_t modes[] = {{"touch", "touch", bindings, 1}};
    static pxa_host_interaction_t descriptor = {
        .struct_size = sizeof(pxa_host_interaction_t),
        .vendor = "M5Stack", .model = PXA_TAB5_MODEL, .hardware_revision = "unknown",
        .firmware_id = app->project_name, .firmware_version = app->version,
        .build_id = build_id.data(),
        .profile_id = "pxa.reference.m5stack-tab5.touch",
        .revision = 1,
        .width = Width(), .height = Height(), .shape = "rectangle",
        .touch = 1, .simultaneous = -1, .max_contacts = static_cast<int8_t>(contacts),
        .controls = controls, .control_count = 1, .modes = modes, .mode_count = 1,
    };
    return pxa_host_interaction_register_with_viewport(&descriptor,
        [](void* context, uint16_t* width, uint16_t* height) {
            static_cast<Board*>(context)->DisplaySize(width, height);
            return *width && *height;
        }, this);
}

esp_err_t Board::ReadGt911(uint16_t reg, uint8_t* data, size_t size) {
    const uint8_t command[] = {uint8_t(reg >> 8), uint8_t(reg)};
    return i2c_master_transmit_receive(gt911_, command, sizeof(command), data, size, 20);
}

void IRAM_ATTR Board::TouchInterrupt(void* context) {
    auto* board = static_cast<Board*>(context);
    board->touch_pending_.store(1, std::memory_order_relaxed);
    board->touch_irq_observed_.store(1, std::memory_order_relaxed);
    board->touch_irq_count_.fetch_add(1, std::memory_order_relaxed);
    if (board->ui_task_) {
        BaseType_t woken = pdFALSE;
        vTaskNotifyGiveFromISR(board->ui_task_, &woken);
        if (woken) portYIELD_FROM_ISR();
    }
}

bool Board::Touch() {
    if (panel_profile_->gt911_touch) {
        const i2c_device_config_t config = {.dev_addr_length = I2C_ADDR_BIT_LEN_7,
            .device_address = gt911_address_, .scl_speed_hz = 400000};
        if (!gt911_address_ ||
            i2c_master_bus_add_device(power_.bus(), &config, &gt911_) != ESP_OK) return false;
        char product[5]{};
        if (ReadGt911(0x8140, reinterpret_cast<uint8_t*>(product), 4) != ESP_OK) return false;
#if CONFIG_PXA_TAB5_GT911_INT_DRIVE_LOW
        const gpio_config_t irq = {.pin_bit_mask = 1ULL << kTouchIrq, .mode = GPIO_MODE_OUTPUT};
        if (gpio_set_level(kTouchIrq, 0) != ESP_OK || gpio_config(&irq) != ESP_OK) return false;
#endif
        // The interrupt line is not used: reports are polled.
        touch_slots_ = m5stack_tab5::kTouchPointers;
        touch_success_ms_ = lv_tick_get();
        ESP_LOGI(kTag, "GT%s touch ready at 0x%02x, polled: %u independent fingers",
                 product, unsigned(gt911_address_), unsigned(touch_slots_));
        return true;
    }
    esp_lcd_panel_io_i2c_config_t io_config{};
    io_config.dev_addr = 0x55; io_config.control_phase_bytes = 1;
    io_config.lcd_cmd_bits = 16; io_config.scl_speed_hz = 100000;
    // A NACK can leave ST7123's bus busy. The panel IO default waits forever,
    // including the driver's NACK drain loop, so bound UI-thread reads.
    io_config.transaction_timeout_ms = 20;
    io_config.flags.disable_control_phase = true;
    if (esp_lcd_new_panel_io_i2c(power_.bus(), &io_config, &touch_io_) != ESP_OK) return false;
    esp_lcd_touch_config_t touch_config{};
    touch_config.x_max = Width(); touch_config.y_max = Height();
    touch_config.rst_gpio_num = GPIO_NUM_NC; touch_config.int_gpio_num = kTouchIrq;
    touch_config.user_data = this;
    touch_config.interrupt_callback = [](esp_lcd_touch_handle_t touch) {
        TouchInterrupt(touch->config.user_data);
    };
    if (esp_lcd_touch_new_i2c_st7123(touch_io_, &touch_config, &touch_) != ESP_OK) return false;
    // The controller may offer more slots than this port tracks; use the first ones.
    if (esp_lcd_panel_io_rx_param(touch_io_, 9, &touch_slots_, 1) != ESP_OK ||
        !touch_slots_ || touch_slots_ > m5stack_tab5::kTouchPointers)
        touch_slots_ = m5stack_tab5::kTouchPointers;
    if (gpio_set_pull_mode(kTouchIrq, GPIO_PULLUP_ONLY) != ESP_OK) return false;
    touch_success_ms_ = lv_tick_get();
    ESP_LOGI(kTag, "%s touch ready at 0x55: %u independent fingers", panel_profile_->name, touch_slots_);
    return true;
}

bool Board::Pointers() {
    for (unsigned id = 0; id < m5stack_tab5::kTouchPointers; ++id) {
        auto* pointer = lv_indev_create();
        if (!pointer) return false;
        pointers_[id] = pointer;
        lv_indev_set_type(pointer, LV_INDEV_TYPE_POINTER);
        lv_indev_set_display(pointer, display_);
        lv_indev_set_driver_data(pointer, this);
        lv_indev_set_user_data(pointer, reinterpret_cast<void*>(uintptr_t(id)));
        lv_timer_set_period(lv_indev_get_read_timer(pointer), 5);
        lv_indev_set_read_cb(pointer, [](lv_indev_t* input, lv_indev_data_t* data) {
            auto* b = static_cast<Board*>(lv_indev_get_driver_data(input));
            const auto id = uint8_t(reinterpret_cast<uintptr_t>(lv_indev_get_user_data(input)));
            bool more = false;
            const auto sample = b->samples_.Read(id, more);
            if (sample.cancel) lv_indev_wait_release(input);
            data->point = {sample.x, sample.y};
            data->timestamp = lv_tick_get();
            data->state = sample.pressed ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
            data->continue_reading = more;
        });
    }
    return true;
}

void Board::CancelPointers() {
    for (unsigned id = 0; id < m5stack_tab5::kTouchPointers; ++id) (void)samples_.Cancel(id);
}

void Board::MountSd() {
    // The card's IO supply is the on-chip LDO channel 4. The slot has no
    // card detect and no card power switch.
    sd_pwr_ctrl_handle_t supply = nullptr;
    const sd_pwr_ctrl_ldo_config_t ldo = {.ldo_chan_id = 4};
    if (sd_pwr_ctrl_new_on_chip_ldo(&ldo, &supply) != ESP_OK) {
        ESP_LOGW(kTag, "TF IO supply unavailable");
        return;
    }
    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    host.slot = SDMMC_HOST_SLOT_0; host.max_freq_khz = CONFIG_PXA_TAB5_SD_CLOCK_KHZ;
    host.pwr_ctrl_handle = supply;
    host.do_transaction = m5stack_tab5_sd_transaction;
    host.flags = SDMMC_HOST_FLAG_1BIT | SDMMC_HOST_FLAG_4BIT | SDMMC_HOST_FLAG_DEINIT_ARG;
    // The slot-0 bus guard serializes the FAT volume's DMA and bounce copies.
    // Keep the bounce buffer in DMA-capable PSRAM so unaligned reads still
    // work while audio/video have reserved the internal DMA heap.
    constexpr size_t bounce_bytes = 16 * 1024;
    constexpr size_t dma_align = 128;
    auto* bounce = heap_caps_aligned_alloc(dma_align, bounce_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA);
    if (bounce && heap_caps_get_allocated_size(bounce) % dma_align) {
        heap_caps_free(bounce);
        bounce = nullptr;
    }
    if (!bounce) {
        // Some SDK configurations cannot allocate external DMA memory.
        // Reserve the original eight-sector buffer internally in that case.
        bounce = heap_caps_aligned_alloc(dma_align, 4096, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
    }
    host.dma_aligned_buffer = bounce;
    host.unaligned_multi_block_rw_max_chunk_size = bounce ? heap_caps_get_allocated_size(bounce) / 512 : 8;
    sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
    slot.width = 4; slot.clk = GPIO_NUM_43; slot.cmd = GPIO_NUM_44;
    slot.d0 = GPIO_NUM_39; slot.d1 = GPIO_NUM_40; slot.d2 = GPIO_NUM_41; slot.d3 = GPIO_NUM_42;
    slot.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;
    const esp_vfs_fat_sdmmc_mount_config_t mount = {.format_if_mount_failed = false,
        .max_files = 8, .allocation_unit_size = 16384};
    sdmmc_card_t* card = nullptr;
    const auto result = esp_vfs_fat_sdmmc_mount(CONFIG_PXA_MOUNT_POINT "/sdcard", &host, &slot, &mount, &card);
    if (result == ESP_OK) {
        sdmmc_card_print_info(stdout, card);
        const auto registered = pxa_board::RegisterSdVolumeCached(CONFIG_PXA_MOUNT_POINT "/sdcard", card);
        ESP_LOGI(kTag, "SDMMC0 volume: %ld", long(registered));
        ESP_LOGI(kTag, "TF bus: %u-bit, %d kHz", 1u << card->log_bus_width, card->max_freq_khz);
        if (bounce) ESP_LOGI(kTag, "TF DMA bounce: %u bytes", unsigned(heap_caps_get_allocated_size(bounce)));
    } else {
        heap_caps_free(bounce);
        (void)sd_pwr_ctrl_del_on_chip_ldo(supply);
        ESP_LOGW(kTag, "No usable TF card (%s); contents preserved", esp_err_to_name(result));
    }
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

bool Board::ReadTouchReport(m5stack_tab5::TouchReport& report) {
    esp_err_t status = ESP_OK;
    bool decoded;
    if (panel_profile_->gt911_touch) {
        // Bit 7 marks a new report. Without it the last one still stands.
        uint8_t state = 0;
        status = ReadGt911(m5stack_tab5::kGt911StatusRegister, &state, 1);
        decoded = status == ESP_OK;
        if (decoded && (state & 0x80)) {
            const size_t count = state & 0x0f;
            std::array<uint8_t, m5stack_tab5::kTouchPointers * m5stack_tab5::kGt911PointBytes> bytes{};
            const size_t size = count * m5stack_tab5::kGt911PointBytes;
            if (count > m5stack_tab5::kTouchPointers) decoded = false;
            else if (count) {
                status = ReadGt911(m5stack_tab5::kGt911PointsRegister, bytes.data(), size);
                decoded = status == ESP_OK && m5stack_tab5::DecodeGt911Touch(
                    std::span<const uint8_t>(bytes.data(), size), Width(), Height(), gt911_report_);
            } else gt911_report_ = {};
            // The controller publishes its next report once this one is acknowledged.
            const uint8_t acknowledge[] = {uint8_t(m5stack_tab5::kGt911StatusRegister >> 8),
                uint8_t(m5stack_tab5::kGt911StatusRegister), 0};
            (void)i2c_master_transmit(gt911_, acknowledge, sizeof(acknowledge), 20);
        }
        if (decoded) report = gt911_report_;
    } else {
        decoded = m5stack_tab5::ReadTouch([&](int reg, uint8_t* p, size_t n) {
            status = esp_lcd_panel_io_rx_param(touch_io_, reg, p, n);
            return status == ESP_OK;
        }, touch_slots_, Width(), Height(), report);
    }
    if (!decoded) {
        static int64_t last_error_us;
        const int64_t now_us = esp_timer_get_time();
        if (now_us - last_error_us >= 1000000) {
            last_error_us = now_us;
            ESP_LOGW(kTag, "Touch report failed: %s",
                status == ESP_OK ? "invalid report" : esp_err_to_name(status));
        }
    }
    return decoded;
}

void Board::Input() {
    const bool installing = pxa_install_input_blocked();
    if (installing && !install_input_blocked_) CancelPointers();
    install_input_blocked_ = installing;
    const uint32_t now = lv_tick_get();
    if (touch_pending_.exchange(0, std::memory_order_relaxed)) touch_schedule_.Request();
    const bool polled = panel_profile_->gt911_touch;
    if (touch_ready_ && touch_schedule_.Due(now, pressed_, !polled && !gpio_get_level(kTouchIrq),
            !polled && touch_irq_observed_.load(std::memory_order_relaxed))) {
        touch_schedule_.Begin(now);
        ++touch_reads_;
        m5stack_tab5::TouchReport report;
        const bool ok = ReadTouchReport(report);
        touch_schedule_.Complete(ok);
        if (!ok) ++touch_errors_;
        if (ok) {
            for (auto& point : report) {
                uint32_t x, y;
                pxa_display_native_to_logical(Width(), Height(), rotation_, point.x, point.y, &x, &y);
                point.x = x; point.y = y;
            }
            touch_success_ms_ = now;
            const bool any = std::any_of(report.begin(), report.end(),
                [](const auto& p) { return p.pressed; });
            const auto count = std::count_if(report.begin(), report.end(),
                [](const auto& p) { return p.pressed; });
            const auto previous_count = std::count_if(physical_.begin(), physical_.end(),
                [](const auto& p) { return p.pressed; });
            if (count != previous_count && (count >= 2 || previous_count >= 2))
                ESP_LOGI(kTag, "Physical touch contacts: %u", unsigned(count));
            if (any && !pressed_) {
                CancelPointers();
                if (takeover_) takeover_(takeover_context_);
                touch_blocked_ = Wake() || touch_blocked_;
            }
            if (any) {
                Wake();
                touch_blocked_ = touch_blocked_ || installing;
            }
            else touch_blocked_ = false;
            if (!touch_blocked_) for (unsigned id = 0; id < report.size(); ++id) {
                const auto& p = report[id];
                const auto& previous = physical_[id];
                if ((p.pressed || previous.pressed) &&
                    !samples_.Push(id, p.pressed ? p.x : previous.x,
                        p.pressed ? p.y : previous.y, p.pressed)) {
                    CancelPointers(); touch_blocked_ = any; break;
                }
            }
            physical_ = report; pressed_ = any;
        }
    }
    if (touch_schedule_.Failed() && pressed_ && now - touch_success_ms_ >= 150) {
        CancelPointers(); physical_ = {}; pressed_ = false; touch_blocked_ = true;
        ESP_LOGW(kTag, "Touch read timed out; all fingers cancelled until release");
    }
}
void Board::Key(pxadb::TestControlKey key) {
    if (Wake() || !ui_) return;
    if (pxa_install_input_blocked()) return;
    if (key == pxadb::TestControlKey::kHome) (void)pxsys_reference_lvgl_home(ui_);
    else if (key == pxadb::TestControlKey::kBack) (void)pxsys_reference_lvgl_back(ui_);
    else if (audio_ready_) {
        int value = audio_.volume() + (key == pxadb::TestControlKey::kVolumeUp ? 5 : -5);
        (void)audio_.SetVolume(uint8_t(std::max(0, std::min(100, value))));
        Status();
    }
}
void Board::Loop() {
    uint32_t status_tick = 0, scan_tick = 0;
    for (;;) {
        Lock(0); lv_lock();
        if (!screen_on_ && pxa_install_input_blocked()) Wake();
        CollectCompletions();
        UpdateUiRenderMode();
        const int64_t input_started = esp_timer_get_time();
        Input();
        input_poll_us_ += esp_timer_get_time() - input_started;
        ++ui_passes_;
        if (surface_dirty_.exchange(false) ||
            (alpha_deferred_until_ && esp_timer_get_time() >= alpha_deferred_until_)) {
            alpha_deferred_until_ = 0;
            if (ui_render_.direct()) {
                // Shell overlay notifications are already represented by
                // LVGL invalid rectangles. Do not turn them into full redraws.
                if (pxa_esp_surface_has_visible_surface()) {
                    ui_render_.RequireFull(); surface_dirty_ = true;
                }
            } else if (!PresentOpaqueSurface()) {
                lv_obj_invalidate(lv_display_get_screen_active(display_));
                // Present a fresh guest frame on this wake, without waiting
                // for a second, unrelated LVGL refresh period.
                lv_refr_now(display_);
            }
        }
        if (lv_tick_elaps(status_tick) >= 1000) {
            power_.PollBattery();
            status_tick = lv_tick_get(); Status(); (void)pxa_board_performance_refresh();
        }
        if (lv_tick_elaps(scan_tick) >= 10000) {
            scan_tick = lv_tick_get();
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
        const int64_t timer_started = esp_timer_get_time();
        const uint32_t delay = lv_timer_handler();
        const uint32_t timer_us = esp_timer_get_time() - timer_started;
        lvgl_timer_us_ += timer_us;
        lvgl_timer_max_us_ = std::max(lvgl_timer_max_us_, timer_us);
        lv_unlock(); Unlock();
        (void)ulTaskNotifyTake(pdTRUE,
            pdMS_TO_TICKS(std::max<uint32_t>(1, std::min<uint32_t>(delay, 10))));
    }
}
void Board::Attach(pxsys_standard_system_t* system, pxsys_reference_lvgl_t* ui) {
    system_ = system; ui_ = ui;
    boot_.Hide();
    if (ui_) (void)pxsys_reference_lvgl_set_lock_changed_callback(ui_, this, [](void* c, bool locked) {
        auto* b = static_cast<Board*>(c);
        pxa_esp_surface_set_display_unlocked(!locked);
        (void)pxa_host_set_display_interactive(!locked);
        b->touch_blocked_ = b->pressed_;
        if (b->pressed_) b->CancelPointers();
    });
    Status();
}
void Board::Status() {
    if (!system_) return;
    pxsys_system_status_snapshot_t s;
    pxsys_system_status_snapshot_init(&s);
    s.brightness_supported = true; s.brightness_percent = light_.percent();
    s.volume_supported = audio_ready_; s.volume_percent = audio_.volume();
    const auto battery = power_.battery();
    s.battery_valid = battery.valid;
    s.battery_percent = battery.percent;
    s.charging = battery.charging;
    auto& wifi = pxa_wifi::Manager::GetInstance();
    const bool connected = wifi_ready_ && wifi.IsConnected();
    s.wifi_supported = wifi_ready_; s.wifi_enabled = wifi_ready_ && wifi_enabled_;
    s.network_connected = s.wifi_connected = connected;
    s.network_type = connected ? PXSYS_NETWORK_WIFI : PXSYS_NETWORK_NONE;
    const int rssi = connected ? wifi.GetRssi() : -100;
    s.network_signal_level = s.wifi_signal_level = !connected || rssi == 0 ? 0 : rssi >= -55 ? 4 : rssi >= -67 ? 3 : rssi >= -75 ? 2 : 1;
    (void)pxa_board_update_status(&s);
    // The Bluetooth controller becomes reachable once the SDIO driver has initialized.
    s.bluetooth_supported = s.bluetooth_supported && wifi_ready_;
    (void)pxsys_system_status_service_update(pxsys_standard_system_status(system_), &s);
}
bool Board::SetWifi(bool enabled) {
    if (!wifi_ready_ || !pxa_board_wifi_set_enabled(enabled)) return false;
    wifi_enabled_ = enabled;
    auto& wifi = pxa_wifi::Manager::GetInstance();
    if (enabled) wifi.StartStation();
    else { wifi.StopConfigAp(); wifi.StopStation(); }
    Status(); return true;
}
bool Board::SetLevel(pxsys_level_control_t type, uint8_t percent) {
    if (type == PXSYS_LEVEL_CONTROL_BRIGHTNESS) {
        light_.SetPercent(percent); ApplyBacklight();
    } else if (type != PXSYS_LEVEL_CONTROL_VOLUME || !audio_ready_ || !audio_.SetVolume(percent)) return false;
    Status(); return true;
}
bool Board::Capture(uint16_t* pixels, size_t count, bool after, pxadb::TestControlCaptureInfo* info) {
    if (!pixels || count < FramePixels() || !Lock(1500)) return false;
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
        if (!rotation) std::memcpy(pixels, frames_[front_], FrameBytes());
        else for (uint32_t y = 0; y < height; ++y) for (uint32_t x = 0; x < width; ++x) {
            uint32_t nx, ny;
            pxa_display_logical_to_native(Width(), Height(), rotation, x, y, &nx, &ny);
            pixels[size_t(y) * width + x] = frames_[front_][size_t(ny) * Width() + nx];
        }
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
    adapter.max_pointers = m5stack_tab5::kTouchPointers;
    adapter.display_size = [](void* c, uint16_t* w, uint16_t* h) {
        static_cast<Board*>(c)->DisplaySize(w, h);
    };
    adapter.route_pointer_down = [](void* c) {
        auto* b = static_cast<Board*>(c);
        if (!b->Lock(1000)) return false;
        lv_lock(); const bool accepted = !b->PhysicalPointerBlocked() && !b->Wake(); lv_unlock(); b->Unlock(); return accepted;
    };
    adapter.inject_pointer = [](void* c, uint8_t id, uint16_t x, uint16_t y, bool down) {
        auto* b = static_cast<Board*>(c);
        if (id >= m5stack_tab5::kTouchPointers || !b->Lock(1000)) return false;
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
// Includes the DMA scan clock and semaphore storage used by the cache-safe ISR.
DRAM_ATTR Board board;
const pxa_board_port_t port = {
    .struct_size = sizeof(pxa_board_port_t),
    .initialize = [](void*) { return board.Initialize(); },
    .display = [](void*) { return board.display(); },
    .display_profile = [](void*, pxsys_display_profile_t* p) { board.DisplayProfile(p); },
    .set_network_enabled = [](void*, pxsys_network_type_t type, uint8_t on) {
        return type == PXSYS_NETWORK_WIFI && board.SetWifi(on) ? PXSYS_STATUS_OK : PXSYS_STATUS_UNSUPPORTED;
    },
    .set_level = [](void*, pxsys_level_control_t type, uint8_t value) {
        return board.SetLevel(type, value) ? PXSYS_STATUS_OK : PXSYS_STATUS_UNSUPPORTED;
    },
    .performance_get = [](void*, pxsys_reference_performance_option_t option) { return pxa_board_performance_get(option); },
    .performance_set = [](void*, pxsys_reference_performance_option_t option, bool on) { return pxa_board_performance_set(option, on); },
    .system_ready = [](void*, pxsys_standard_system_t* s, pxsys_reference_lvgl_t* ui) { board.Attach(s, ui); },
    .show_initial_frame = [](void*) { board.InitialFrame(); },
    .configure_diagnostics = [](void*) { return board.Diagnostics(); },
    .capture_displayed_rgb565 = [](void*, uint16_t* p, size_t n) { return board.Capture(p, n, false); },
    .set_idle_dim = [](void*, bool on, uint8_t value) { board.Dim(on, value); },
    .idle_screen_off = [](void*) { board.ScreenOff(); },
    .lock_display = [](void*, uint32_t ms) { return board.Lock(ms); },
    .unlock_display = [](void*) { board.Unlock(); },
    .supported_rotations = 15,
    .set_display_rotation = [](void*, uint8_t rotation) { return board.SetRotation(rotation); },
    .prepare_catalog_storage = [](void*) { board.PrepareCatalogStorage(); },
    .wake_for_gamepad = [](void*) { return board.Wake(); },
};
}
extern "C" const pxa_board_port_t* pxa_board_selected(void) { return &port; }

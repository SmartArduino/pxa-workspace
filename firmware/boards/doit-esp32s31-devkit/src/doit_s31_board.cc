// SPDX-License-Identifier: Apache-2.0
#include "pxa_board.h"
#include "doit_s31_panel.h"
#include "doit_s31_audio.h"
#include "doit_s31_camera.h"
#include "doit_s31_surface.h"
#include "doit_s31_scanout.h"
#include "doit_s31_touch.h"
#include "doit_s31_bus.h"
#include <algorithm>
#include <cstdlib>
#include <atomic>
#include <cstring>
#include <driver/gpio.h>
#include <driver/ledc.h>
#include <driver/sdmmc_host.h>
#include <driver/uart.h>
#include <driver/uart_vfs.h>
#include <esp_heap_caps.h>
#include <esp_attr.h>
#include <esp_lcd_panel_rgb.h>
#include <freertos/idf_additions.h>
#include "doit_s31_config.h"

#include <esp_log.h>
#include <esp_lv_decoder.h>
#include <esp_netif_sntp.h>
#include <esp_timer.h>
#include <esp_rom_sys.h>
#include <esp_vfs_fat.h>
#include <esp_wifi.h>
#include <pxa/display_rotation.h>
#include <pxa/pxa_host.h>
#include <pxa_board_api.h>
#include <pxa_board_common/boot_screen.h>
#include <pxa_board_common/ledc_backlight.h>
#include <pxa_board_common/sd_volume.h>
#include <pxadb/pxadb_service.h>
#include <pxadb_pointer_samples.h>
#include <pxa_wifi/manager.h>
#if PXA_DOIT_S31_PANEL_DIAGNOSTICS
#include <esp_rom_gpio.h>
#include <soc/gpio_sig_map.h>
#endif

namespace {
constexpr int kWidth = DOIT_S31_LCD_WIDTH, kHeight = DOIT_S31_LCD_HEIGHT;
constexpr size_t kPixels = size_t(kWidth) * kHeight, kBytes = kPixels * 2;
constexpr char kTag[] = "doit_s31";
constexpr uint8_t kTouchAddress = 0x55;
constexpr gpio_num_t kTouchIrq = GPIO_NUM_38;
constexpr unsigned kTouchTimeoutMs = 3;
constexpr UBaseType_t kTouchTaskPriority = 7;
class Board {
public:
    bool Initialize();
    void DeferControl();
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
        screen_on_ = false; ApplyBacklight();
        pxa_esp_surface_set_display_unlocked(false);
        (void)pxa_host_set_display_interactive(false);
    }
    bool Wake();
    bool Capture(uint16_t*, size_t, bool, pxadb::TestControlCaptureInfo* = nullptr);
    bool Diagnostics();
    bool SetRotation(uint8_t);
    void DisplaySize(uint16_t* width, uint16_t* height) const {
        const uint8_t rotation = rotation_;
        *width = pxa_display_logical_width(kWidth, kHeight, rotation);
        *height = pxa_display_logical_height(kWidth, kHeight, rotation);
    }
private:
#if PXA_DOIT_S31_PANEL_DIAGNOSTICS
    void PanelDiagnosticKey(pxadb::TestControlKey);
    void PanelDiagnosticDraw(uint16_t*);
    unsigned diagnostic_clock_ = 0, diagnostic_pattern_ = 0, diagnostic_light_ = 0;
    bool diagnostic_phase_ = false;
#endif
    bool Touch(bool& zero_scan);
    doit_s31::ScanoutClock::Timing TouchTiming();
    bool WaitTouchBlank(uint32_t transfer_us, uint32_t* ends_at_us = nullptr);
    bool TouchRead(uint16_t, uint8_t*, size_t);
    bool TouchReadInWindow(uint16_t, uint8_t*, size_t, uint32_t ends_at_us, bool receive_only = false);
    bool TouchWaitNormal(uint8_t&);
    bool TouchWake(uint8_t);
    void TouchLoop();
    bool Pointers();
    void CancelPointers();
    void Sd();
    void Loop();
    void Input();
    void ApplyTouch(const doit_s31::TouchReport&);
    void Key(pxadb::TestControlKey);
    void Status();
    void CollectCompletions();
    void WaitScan();
    void ApplyBacklight();
    static bool IRAM_ATTR Vsync(esp_lcd_panel_handle_t, const esp_lcd_rgb_panel_event_data_t*, void*);
    static bool IRAM_ATTR FrameComplete(esp_lcd_panel_handle_t, const esp_lcd_rgb_panel_event_data_t*, void*);
    static void IRAM_ATTR TouchIrq(void*);
    static void Flush(lv_display_t*, const lv_area_t*, uint8_t*);
    SemaphoreHandle_t mutex_ = nullptr, frame_done_ = nullptr, scan_ready_ = nullptr, input_ready_ = nullptr;
    StaticSemaphore_t frame_done_storage_{}, scan_ready_storage_{}, input_ready_storage_{};
    esp_lcd_panel_handle_t panel_ = nullptr;
    i2c_master_bus_handle_t bus_ = nullptr;
    i2c_master_dev_handle_t touch_io_ = nullptr;
    esp_timer_handle_t touch_window_timer_ = nullptr;
    StaticSemaphore_t touch_window_storage_{};
    SemaphoreHandle_t touch_window_ready_ = nullptr;
    uint8_t touch_slots_ = 0;
    uint16_t touch_width_ = 0, touch_height_ = 0;
    uint32_t touch_used_frame_ = 0;
    portMUX_TYPE touch_lock_ = portMUX_INITIALIZER_UNLOCKED;
    std::array<doit_s31::TouchReport, 8> touch_pending_{};
    size_t touch_pending_count_ = 0;
    uint32_t touch_success_ms_ = 0;
    uint32_t touch_window_misses_ = 0, touch_late_reads_ = 0, touch_bus_errors_ = 0;
    uint32_t touch_max_start_delay_us_ = 0, touch_window_overruns_ = 0;
    esp_err_t touch_last_bus_error_ = ESP_OK;
    bool touch_failed_ = false, touch_overflow_ = false;
    doit_s31::TouchReport physical_{};
    esp_lv_decoder_handle_t decoder_ = nullptr;
    uint16_t* frames_[2]{};
    uint16_t* rotation_pixels_ = nullptr;
    std::atomic<uint8_t> rotation_{0};
    portMUX_TYPE scan_lock_ = portMUX_INITIALIZER_UNLOCKED;
    doit_s31::ScanoutClock scan_clock_;
    struct Presentation {
        uint64_t frame_id, input_us;
        uint32_t raster_us, fence;
        unsigned buffer;
        bool capture;
    };
    std::array<Presentation, 4> pending_{};
    unsigned pending_head_ = 0, pending_count_ = 0;
    unsigned front_ = 0, submitted_ = 0;
    uint64_t completed_ = 0, completed_us_ = 0;
    bool frame_valid_ = false, capture_refresh_ = false;
    std::atomic<bool> backlight_ready_{false};
    uint64_t boot_visible_us_ = 0;
    unsigned missed_surfaces_ = 0;
    std::atomic<uint32_t> light_state_{UINT32_MAX};
    lv_display_t* display_ = nullptr;
    lv_indev_t* pointers_[doit_s31::kTouchPointers]{};
    bool pressed_ = false, touch_blocked_ = false;
    std::atomic<bool> surface_dirty_{true}, wifi_ready_{false};
    bool screen_on_ = true, audio_ready_ = false;
    std::atomic<bool> wifi_enabled_{true};
    pxa_board_common::LedcBacklight light_;
    pxa_board_common::BootScreen boot_;
    DoitS31Audio audio_;
    pxsys_standard_system_t* system_ = nullptr;
    pxsys_reference_lvgl_t* ui_ = nullptr;
    pxadb::PointerSamples<doit_s31::kTouchPointers> samples_;
    pxadb::TestControlTakeoverCallback takeover_ = nullptr;
    void* takeover_context_ = nullptr;
};

bool Board::Initialize() {
    // Route console and PXADB through one UART driver. Polled ROM/stdio TX
    // alongside buffered protocol TX can splice logs into screenshot frames.
    const uart_config_t console = {.baud_rate = CONFIG_ESP_CONSOLE_UART_BAUDRATE, .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE, .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE, .source_clk = UART_SCLK_DEFAULT};
    if (uart_param_config(UART_NUM_0, &console) != ESP_OK ||
        uart_set_pin(UART_NUM_0, 58, 59, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE) != ESP_OK ||
        uart_driver_install(UART_NUM_0, 4096, 0, 0, nullptr, 0) != ESP_OK) return false;
    uart_vfs_dev_use_driver(UART_NUM_0);
    mutex_ = xSemaphoreCreateRecursiveMutex();
    // The DMA ISR must access this queue while Flash/PSRAM caches are disabled.
    frame_done_ = xSemaphoreCreateBinaryStatic(&frame_done_storage_);
    scan_ready_ = xSemaphoreCreateBinaryStatic(&scan_ready_storage_);
    input_ready_ = xSemaphoreCreateBinaryStatic(&input_ready_storage_);
    if (!mutex_ || !frame_done_ || !scan_ready_ || !input_ready_) return false;
    const ledc_timer_config_t timer = {.speed_mode = LEDC_LOW_SPEED_MODE,
        .duty_resolution = LEDC_TIMER_10_BIT, .timer_num = LEDC_TIMER_0,
        .freq_hz = 20000, .clk_cfg = LEDC_AUTO_CLK};
    const ledc_channel_config_t channel = {.gpio_num = doit_s31::kBacklight, .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel = LEDC_CHANNEL_0, .timer_sel = LEDC_TIMER_0, .duty = 0};
    if (ledc_timer_config(&timer) != ESP_OK || ledc_channel_config(&channel) != ESP_OK) return false;
    light_.Configure(LEDC_CHANNEL_0);
    touch_window_ready_ = xSemaphoreCreateBinaryStatic(&touch_window_storage_);
    const esp_timer_create_args_t timer_args = {
        .callback = [](void* ready) { xSemaphoreGive(static_cast<SemaphoreHandle_t>(ready)); },
        .arg = touch_window_ready_, .dispatch_method = ESP_TIMER_TASK, .name = "s31_touch_vfp",
    };
    if (esp_timer_create(&timer_args, &touch_window_timer_) != ESP_OK)
        ESP_LOGW(kTag, "Touch VFP timer unavailable; using tick-based waits");
    // GPIO9 同时复位屏幕和触摸。只能在 LVGL 持有帧缓冲、相机和音频
    // 持有 I2C0 之前重试。删 RGB 面板会释放两个帧缓冲，不能沿用旧指针。
    bool touch_ready = false;
    for (unsigned attempt = 0; ; ++attempt) {
        if (doit_s31_panel_create(&panel_) != ESP_OK ||
            esp_lcd_rgb_panel_get_frame_buffer(panel_, 2,
                reinterpret_cast<void**>(&frames_[0]), reinterpret_cast<void**>(&frames_[1])) != ESP_OK) return false;
        const esp_lcd_rgb_panel_event_callbacks_t callbacks = {
            .on_vsync = Vsync, .on_frame_buf_complete = FrameComplete,
        };
        if (esp_lcd_rgb_panel_register_event_callbacks(panel_, &callbacks, this) != ESP_OK ||
            esp_lcd_panel_init(panel_) != ESP_OK) return false;
        vTaskDelay(pdMS_TO_TICKS(100));
        bool zero_scan = false;
        touch_ready = Touch(zero_scan);
        if (!touch_ready || !zero_scan) break;
        if (attempt == 2) {
            ESP_LOGW(kTag, "ST7102 scan still zero after two retries, keeping IRQ sampling");
            break;
        }
        ESP_LOGW(kTag, "ST7102 zero scan, stopping RGB before shared reset (%u/2)", attempt + 1);
        if (i2c_master_bus_rm_device(touch_io_) != ESP_OK || i2c_del_master_bus(bus_) != ESP_OK ||
            esp_lcd_panel_del(panel_) != ESP_OK) return false;
        touch_io_ = nullptr;
        bus_ = nullptr;
        panel_ = nullptr;
        frames_[0] = frames_[1] = nullptr;
        scan_clock_ = doit_s31::ScanoutClock{};
        touch_used_frame_ = 0;
        (void)xSemaphoreTake(scan_ready_, 0);
        (void)xSemaphoreTake(frame_done_, 0);
        (void)xSemaphoreTake(touch_window_ready_, 0);
    }
    lv_init();
    lv_tick_set_cb([]() -> uint32_t { return esp_timer_get_time() / 1000; });
    display_ = lv_display_create(kWidth, kHeight);
    if (!display_) return false;
    lv_display_set_color_format(display_, LV_COLOR_FORMAT_RGB565);
    lv_display_set_user_data(display_, this);
    // LVGL redraws the complete trusted UI before guest composition. Render
    // directly into the two DMA buffers, starting away from scanout buffer 0.
    // FULL mode is required: a retained partial background would contain guests.
    lv_display_set_buffers(display_, frames_[1], frames_[0], kBytes, LV_DISPLAY_RENDER_MODE_FULL);
    lv_display_set_flush_cb(display_, Flush);
    if (esp_lv_decoder_init(&decoder_) != ESP_OK) return false;
    boot_.Show(display_);
    InitialFrame();
    if (!touch_ready) {
        if (touch_window_timer_) (void)esp_timer_delete(touch_window_timer_);
        touch_window_timer_ = nullptr;
        ESP_LOGW(kTag, "Touch unavailable; PXADB input remains available");
    }
    DoitS31InitializeCamera(bus_);
    if (!Pointers()) return false;
    audio_ready_ = audio_.Initialize(bus_);
    if (!audio_ready_) ESP_LOGW(kTag, "Audio unavailable");
    if (touch_ready) {
        TaskHandle_t task = nullptr;
        // Keep the sampler and its I2C buffers in SRAM, on the core that owns
        // GPIO, I2C and VSYNC interrupts. The sampler preempts UI and guest work.
        if (xTaskCreatePinnedToCoreWithCaps([](void* c) { static_cast<Board*>(c)->TouchLoop(); },
                "doit_s31_touch", 6144, this, kTouchTaskPriority, &task, xPortGetCoreID(),
                MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) == pdPASS) {
            const auto service = gpio_install_isr_service(ESP_INTR_FLAG_IRAM);
            if ((service != ESP_OK && service != ESP_ERR_INVALID_STATE) ||
                gpio_set_intr_type(kTouchIrq, GPIO_INTR_NEGEDGE) != ESP_OK ||
                gpio_isr_handler_add(kTouchIrq, TouchIrq, task) != ESP_OK)
                ESP_LOGW(kTag, "Touch IRQ unavailable; sampling GPIO38 level");
            ESP_LOGI(kTag, "Touch sampler: CPU%d priority=%u internal stack, VFP timer=%u",
                xPortGetCoreID(), unsigned(kTouchTaskPriority), unsigned(touch_window_timer_ != nullptr));
        } else {
            if (touch_window_timer_) (void)esp_timer_delete(touch_window_timer_);
            touch_window_timer_ = nullptr;
            ESP_LOGW(kTag, "Touch sampling task could not start");
        }
    }
    Sd();
    pxa_esp_surface_set_frame_ready_callback([](void* c) {
        static_cast<Board*>(c)->surface_dirty_.store(true);
    }, this);
    if (xTaskCreatePinnedToCore([](void* c) { static_cast<Board*>(c)->Loop(); },
        "doit_s31_ui", 12288, this, 4, nullptr, 0) != pdPASS) return false;
    if (xTaskCreate([](void* c) {
        auto* b = static_cast<Board*>(c);
        pxa_wifi::Config config; config.ssid_prefix = "PXA-DOIT-S31";
        b->wifi_enabled_ = pxa_board_wifi_get_enabled();
        if (pxa_wifi::Manager::GetInstance().Initialize(config)) {
            esp_sntp_config_t clock = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
            clock.wait_for_sync = false;
            (void)esp_netif_sntp_init(&clock);
            if (b->wifi_enabled_) pxa_wifi::Manager::GetInstance().StartStation();
            b->wifi_ready_ = true;
        }
        vTaskDelete(nullptr);
    }, "doit_s31_wifi", 6144, this, 2, nullptr) != pdPASS) return false;
    ESP_LOGI(kTag, "LCD timing: PCLK=%lu Hz, HSW/HBP/HFP=%u/%u/%u, VSW/VBP/VFP=%u/%u/%u, total=%ux%u",
        static_cast<unsigned long>(DOIT_S31_LCD_PCLK_HZ), DOIT_S31_LCD_HSYNC,
        DOIT_S31_LCD_HBP, DOIT_S31_LCD_HFP, DOIT_S31_LCD_VSYNC, DOIT_S31_LCD_VBP,
        DOIT_S31_LCD_VFP, DOIT_S31_LCD_LINE_CLOCKS, DOIT_S31_LCD_TOTAL_LINES);
    return true;
}

void Board::Flush(lv_display_t* display, const lv_area_t*, uint8_t* data) {
    auto* b = static_cast<Board*>(lv_display_get_user_data(display));
    b->CollectCompletions();
    auto* logical = reinterpret_cast<uint16_t*>(data);
    const uint8_t rotation = b->rotation_;
    const unsigned next = b->submitted_ ^ 1u;
    auto* output = b->frames_[next];
    if (logical != (rotation ? b->rotation_pixels_ : output) ||
        b->pending_count_ == b->pending_.size()) abort();
    uint16_t width, height;
    b->DisplaySize(&width, &height);
    pxa_esp_surface_frame_t frame{};
    const bool acquired = pxa_esp_surface_acquire_latest(&frame);
    if (!acquired && pxa_esp_surface_has_visible_surface()) ++b->missed_surfaces_;
    if (acquired) doit_s31::Compose(frame, logical, 0, 0, width, height, width, width, height);
    if (pxa_board_performance_get(PXSYS_REFERENCE_PERFORMANCE_OVERLAY))
        pxa_board_performance_draw_rgb565(logical, width, height, width,
            0, 0, width, height, false);
    if (rotation) doit_s31::RotateFrame(logical, output, width, height, rotation);
#if PXA_DOIT_S31_PANEL_DIAGNOSTICS
    b->PanelDiagnosticDraw(output);
#endif
    const uint64_t frame_id = acquired ? frame.frame_id : 0;
    const uint64_t input_us = acquired ? frame.input_timestamp_us : 0;
    const uint32_t raster_us = acquired ? frame.raster_ready_tick_us : 0;
    if (acquired) pxa_esp_surface_release_frame(frame.lease);
    (void)xSemaphoreTake(b->frame_done_, 0);
    const auto result = esp_lcd_panel_draw_bitmap(b->panel_, 0, 0, kWidth, kHeight, output);
    if (result != ESP_OK) {
        ESP_LOGE(kTag, "RGB presentation failed: %s", esp_err_to_name(result));
        abort(); // Buffer ownership is unknown after a failed presentation.
    }
    // The GDMA link switch releases the old native buffer for the next flush.
    if (xSemaphoreTake(b->frame_done_, pdMS_TO_TICKS(200)) != pdTRUE) {
        ESP_LOGE(kTag, "RGB DMA link switch stalled"); abort();
    }
    b->submitted_ = next;
    portENTER_CRITICAL(&b->scan_lock_);
    const uint32_t fence = b->scan_clock_.Fence();
    portEXIT_CRITICAL(&b->scan_lock_);
    b->pending_[(b->pending_head_ + b->pending_count_++) % b->pending_.size()] =
        {frame_id, input_us, raster_us, fence, next, b->capture_refresh_};
    b->CollectCompletions();
    b->ApplyBacklight();
    lv_display_flush_ready(display);
}

bool IRAM_ATTR Board::Vsync(esp_lcd_panel_handle_t, const esp_lcd_rgb_panel_event_data_t*, void* c) {
    auto* b = static_cast<Board*>(c);
    portENTER_CRITICAL_ISR(&b->scan_lock_);
    b->scan_clock_.Complete(uint32_t(esp_timer_get_time()));
    portEXIT_CRITICAL_ISR(&b->scan_lock_);
    BaseType_t woken = pdFALSE;
    xSemaphoreGiveFromISR(b->scan_ready_, &woken);
    return woken == pdTRUE;
}
bool IRAM_ATTR Board::FrameComplete(esp_lcd_panel_handle_t, const esp_lcd_rgb_panel_event_data_t*, void* c) {
    auto* b = static_cast<Board*>(c);
    BaseType_t woken = pdFALSE;
    xSemaphoreGiveFromISR(b->frame_done_, &woken);
    return woken == pdTRUE;
}

void IRAM_ATTR Board::TouchIrq(void* task) {
    BaseType_t woken = pdFALSE;
    vTaskNotifyGiveFromISR(static_cast<TaskHandle_t>(task), &woken);
    if (woken) portYIELD_FROM_ISR();
}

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
    if (xSemaphoreTake(scan_ready_, pdMS_TO_TICKS(200)) != pdTRUE) {
        ESP_LOGE(kTag, "RGB scanout stalled");
        abort();
    }
}

void Board::CollectCompletions() {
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
        boot_visible_us_ = esp_timer_get_time();
        backlight_ready_ = true;
        ApplyBacklight();
        ESP_LOGI(kTag, "Boot logo visible at %lu ms, completed scan=%llu us",
            static_cast<unsigned long>(esp_log_timestamp()), completed_us_);
    }
    lv_unlock(); Unlock();
}

doit_s31::ScanoutClock::Timing Board::TouchTiming() {
    portENTER_CRITICAL(&scan_lock_);
    auto timing = scan_clock_.Latest();
    portEXIT_CRITICAL(&scan_lock_);
#if PXA_DOIT_S31_PANEL_DIAGNOSTICS
    // Diagnostic keys can change PCLK at runtime.
    if (timing.period_us < 12000 || timing.period_us > 31500) timing.period_us = 0;
#else
    timing.period_us = doit_s31::TouchFramePeriodUs(timing.period_us);
#endif
    return timing;
}

void Board::DeferControl() {
    // 在获取 I2C 驱动锁之前让出前消隐区。不能持锁等 VSYNC，也不能让
    // RGB 停扫阻塞音量及相机控制。这里只延迟寄存器操作，不延迟音视频数据。
    const int64_t deadline = esp_timer_get_time() + 6000;
    do {
        const auto timing = TouchTiming();
        const uint32_t age = uint32_t(esp_timer_get_time()) - timing.timestamp_us;
        if (!doit_s31::DeferForTouch(timing.period_us, age)) return;
        vTaskDelay(1);
    } while (esp_timer_get_time() < deadline);
}

bool Board::WaitTouchBlank(uint32_t transfer_us, uint32_t* ends_at_us) {
    const int64_t deadline = esp_timer_get_time() + 100000;
    do {
        const auto timing = TouchTiming();
        const uint32_t period_us = timing.period_us;
        if (!period_us || timing.frame == touch_used_frame_) {
            vTaskDelay(1);
            continue;
        }
        const auto window = doit_s31::TouchBlankWindow(period_us, transfer_us);
        if (!window.start_us) return false;
        const uint32_t age = uint32_t(esp_timer_get_time()) - timing.timestamp_us;
        if (window.Allows(age)) {
            touch_used_frame_ = timing.frame;
            touch_max_start_delay_us_ = std::max(touch_max_start_delay_us_, age - window.start_us);
            if (ends_at_us) *ends_at_us = timing.timestamp_us + window.end_us;
            return true;
        }
        const uint32_t wait_us = age < window.start_us ? window.start_us - age : 0;
        if (wait_us >= 50 && touch_window_timer_ &&
            esp_timer_start_once(touch_window_timer_, wait_us) == ESP_OK) {
            if (xSemaphoreTake(touch_window_ready_, pdMS_TO_TICKS(35)) != pdTRUE)
                (void)esp_timer_stop(touch_window_timer_);
        } else if (!wait_us) {
            vTaskDelay(1);
        } else if (wait_us > 1500) {
            vTaskDelay(pdMS_TO_TICKS((wait_us - 500) / 1000));
        } else {
            esp_rom_delay_us(std::min<uint32_t>(wait_us, 50));
        }
    } while (esp_timer_get_time() < deadline);
    return false;
}

bool Board::TouchRead(uint16_t reg, uint8_t* output, size_t size) {
    uint32_t ends_at_us;
    if (!WaitTouchBlank(doit_s31::TouchReadTimeUs(size), &ends_at_us)) {
        ++touch_window_misses_;
        return false;
    }
    return TouchReadInWindow(reg, output, size, ends_at_us);
}

bool Board::TouchReadInWindow(uint16_t reg, uint8_t* output, size_t size, uint32_t ends_at_us,
                              bool receive_only) {
    const auto has_time = [ends_at_us](uint32_t cost) {
        return int32_t(ends_at_us - uint32_t(esp_timer_get_time())) >= int32_t(cost);
    };
    if (!receive_only) {
        if (!has_time(doit_s31::TouchReadTimeUs(size))) {
            ++touch_late_reads_;
            return false;
        }
        // Protocol A selects the 16-bit register with a STOP before a separate read.
        const uint8_t address[] = {uint8_t(reg >> 8), uint8_t(reg)};
        const auto selected = i2c_master_transmit(touch_io_, address, sizeof(address), kTouchTimeoutMs);
        esp_rom_delay_us(5);
        if (selected != ESP_OK) {
            ++touch_bus_errors_;
            touch_last_bus_error_ = selected;
            return false;
        }
    }
    // Bus arbitration or preemption can consume the budget after register selection.
    if (!has_time(doit_s31::TouchReceiveTimeUs(size))) {
        ++touch_late_reads_;
        return false;
    }
    const auto received = i2c_master_receive(touch_io_, output, size, kTouchTimeoutMs);
    esp_rom_delay_us(5);
    if (!has_time(0)) ++touch_window_overruns_;
    if (received != ESP_OK) {
        ++touch_bus_errors_;
        touch_last_bus_error_ = received;
    }
    return received == ESP_OK;
}

bool Board::TouchWaitNormal(uint8_t& status) {
    const int64_t deadline = esp_timer_get_time() + 1000000;
    do {
        status = 0xff;
        if (TouchRead(1, &status, 1)) {
            if (status == 0) return true;
            if (status != 1 && status != 3 && status != 5 && status != 6) return false;
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    } while (esp_timer_get_time() < deadline);
    return false;
}

bool Board::TouchWake(uint8_t expected_status) {
    if (expected_status != 3 && expected_status != 5 && expected_status != 6) return false;
    uint8_t previous = 0;
    for (unsigned attempt = 0; attempt < 3; ++attempt) {
        uint8_t status, control;
        if (!TouchRead(1, &status, 1) || status != expected_status ||
            !TouchRead(2, &control, 1) || (control & ~0x20) != 0x02 ||
            (attempt && control != previous)) return false;
        previous = control;
    }
    // Clear PowerDown once, preserving ProximityEnable and leaving RESET clear.
    const uint8_t command[] = {0, 2, uint8_t(previous & 0x20)};
    if (!WaitTouchBlank(doit_s31::TouchReadTimeUs(sizeof(command)))) return false;
    const auto result = i2c_master_transmit(touch_io_, command, sizeof(command), kTouchTimeoutMs);
    esp_rom_delay_us(5);
    return result == ESP_OK;
}

bool Board::Touch(bool& zero_scan) {
    zero_scan = false;
    i2c_master_bus_config_t bus_config{};
    bus_config.i2c_port = I2C_NUM_0; bus_config.sda_io_num = GPIO_NUM_0;
    bus_config.scl_io_num = GPIO_NUM_1; bus_config.clk_source = I2C_CLK_SRC_DEFAULT;
    bus_config.intr_priority = 2;
    bus_config.glitch_ignore_cnt = 7; bus_config.flags.enable_internal_pullup = true;
    // SPI initialization is finished and CS remains high before this bus owns GPIO0/1.
    if (i2c_new_master_bus(&bus_config, &bus_) != ESP_OK) return false;
    const gpio_config_t irq = {.pin_bit_mask = 1ULL << kTouchIrq, .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE, .hys_ctrl_mode = GPIO_HYS_SOFT_ENABLE};
    if (gpio_config(&irq) != ESP_OK || !gpio_get_level(GPIO_NUM_9) ||
        !gpio_get_level(GPIO_NUM_61)) return false;
    bool acknowledged = false;
    for (unsigned attempt = 0; attempt < 3 && !acknowledged; ++attempt) {
        if (WaitTouchBlank(doit_s31::TouchReadTimeUs(0)))
            acknowledged = i2c_master_probe(bus_, kTouchAddress, 30) == ESP_OK;
    }
    if (!acknowledged) {
        ESP_LOGW(kTag, "ST7102 touch at 0x55 did not ACK during the RGB blanking probes");
        return false;
    }
    i2c_device_config_t device{};
    device.dev_addr_length = I2C_ADDR_BIT_LEN_7;
    device.device_address = kTouchAddress;
    device.scl_speed_hz = doit_s31::kTouchBusHz;
    // A wedged transfer must release the shared bus within a touch window.
    device.scl_wait_us = 1000;
    if (i2c_master_bus_add_device(bus_, &device, &touch_io_) != ESP_OK) return false;

    uint8_t status;
    if (!TouchWaitNormal(status) && (!TouchWake(status) || !TouchWaitNormal(status))) {
        ESP_LOGW(kTag, "ST7102 touch not ready, status=0x%02x (device=%u error=%u)",
            status, status & 15, status >> 4);
        return false;
    }

    uint8_t info[16]{}, chip = 0, capabilities = 0;
    bool valid = false;
    for (unsigned attempt = 0; attempt < 3; ++attempt) {
        uint8_t repeat[16], repeated_chip, repeated_capabilities;
        if (TouchRead(0, info, sizeof(info)) && info[1] == 0 &&
            TouchRead(0, repeat, sizeof(repeat)) &&
            std::equal(info, info + 10, repeat) && std::equal(info + 12, info + 16, repeat + 12) &&
            TouchRead(0xf4, &chip, 1) && chip && chip != 0xff &&
            TouchRead(0xf0, &capabilities, 1) && (capabilities & 0x10) &&
            TouchRead(0xf4, &repeated_chip, 1) && repeated_chip == chip &&
            TouchRead(0xf0, &repeated_capabilities, 1) && repeated_capabilities == capabilities) {
            valid = true;
            break;
        }
    }
    touch_slots_ = info[9];
    touch_width_ = uint16_t((info[5] & 0x3f) << 8 | info[6]);
    touch_height_ = uint16_t((info[7] & 0x3f) << 8 | info[8]);
    if (!valid || !touch_slots_ || touch_slots_ > doit_s31::kTouchPointers ||
        touch_width_ < 2 || touch_height_ < 2) {
        ESP_LOGW(kTag, "ST7102 touch identity invalid: status=0x%02x chip=0x%02x capabilities=0x%02x slots=%u",
            info[1], chip, capabilities, touch_slots_);
        return false;
    }
    // 读到正确 ID 仍可能遇到 EN 后不扫描。仅对连续零计数做启动重试。
    // 非零但静止的计数需结合运行日志排查，不能在这里反复触发共享复位。
    zero_scan = doit_s31::ConfirmZeroScan([this]() -> int {
        uint8_t state, data[2];
        if (!TouchRead(1, &state, 1) || state != 0 || !TouchRead(0x0a, data, 2)) {
            ESP_LOGW(kTag, "ST7102 startup scan unavailable, skipping reset");
            return -1;
        }
        const int count = (data[0] << 8) | data[1];
        ESP_LOGI(kTag, "ST7102 startup scan=%d", count);
        return count;
    }, [](unsigned ms) { vTaskDelay(pdMS_TO_TICKS(ms)); });
    ESP_LOGI(kTag, "ST7102 touch ready: I2C0 0x55 %lu kHz in RGB blanking, chip=0x%02x FW=%02x revision=%02x%02x%02x%02x range=%ux%u slots=%u",
        static_cast<unsigned long>(doit_s31::kTouchBusHz / 1000), chip, info[0], info[12], info[13],
        info[14], info[15], touch_width_, touch_height_, touch_slots_);
    return true;
}

void Board::TouchLoop() {
    using doit_s31::TouchResult;
    uint32_t reads = 0, errors = 0, reports = 0, invalid = 0, checksums = 0;
    uint32_t retries = 0, recovered = 0;
    int64_t health_us = 0;
    doit_s31::ReportSelection selection;
    const size_t length = 5 + 7 * touch_slots_;
    for (;;) {
        if (gpio_get_level(kTouchIrq)) ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(5));
        const auto health_due = [&] {
            return esp_timer_get_time() - health_us >= 10000000 && !doit_s31::ControlActivity::Busy();
        };
        if (gpio_get_level(kTouchIrq) && !health_due()) continue;

        // 等待期间可能来了新触点。预留一整包的时间，进窗口后再次判断 INT。
        uint32_t end = 0;
        const bool window = WaitTouchBlank(doit_s31::TouchReadTimeUs(length), &end);
        if (!window) ++touch_window_misses_;
        const auto remaining = [&] { return int32_t(end - uint32_t(esp_timer_get_time())); };
        if (gpio_get_level(kTouchIrq)) {
            if (!health_due()) continue;
            health_us = esp_timer_get_time();
            selection.Invalidate();
            uint8_t registers[11]{0xff};
            bool ok = window && TouchReadInWindow(1, registers, sizeof(registers), end);
            if (!ok && window && gpio_get_level(kTouchIrq) && !doit_s31::ControlActivity::Busy() &&
                remaining() >= int32_t(doit_s31::TouchReadTimeUs(sizeof(registers)) + 50))
                ok = TouchReadInWindow(1, registers, sizeof(registers), end);
            ESP_LOGI(kTag, "Touch: IRQ=%d status=0x%02x scan=%u read=%d polls=%lu errors=%lu reports=%lu "
                "window=%lu late=%lu bus=%lu last_bus=%s invalid=%lu crc=%lu retry=%lu recovered=%lu "
                "start_delay_max_us=%lu overruns=%lu",
                gpio_get_level(kTouchIrq), registers[0], unsigned(registers[9]) * 256 + registers[10], ok,
                (unsigned long)reads, (unsigned long)errors, (unsigned long)reports,
                (unsigned long)touch_window_misses_, (unsigned long)touch_late_reads_,
                (unsigned long)touch_bus_errors_, esp_err_to_name(touch_last_bus_error_),
                (unsigned long)invalid, (unsigned long)checksums, (unsigned long)retries,
                (unsigned long)recovered, (unsigned long)touch_max_start_delay_us_,
                (unsigned long)touch_window_overruns_);
            touch_max_start_delay_us_ = 0;
            continue;
        }

        ++reads;
        doit_s31::TouchReport report{};
        const auto read = [&](bool receive_only) {
            const auto result = doit_s31::ReadTouch([&](uint16_t reg, uint8_t* data, size_t size) {
                return TouchReadInWindow(reg, data, size, end, receive_only);
            }, touch_slots_, touch_width_, touch_height_, report);
            if (result == TouchResult::Checksum) ++checksums;
            if (result == TouchResult::Invalid || result == TouchResult::Checksum ||
                result == TouchResult::AllOnes) ++invalid;
            return result;
        };
        // 仅连续坐标包可复用 0x0010。读完坏包时 INT 可能已释放，此时
        // 再读会取到旧包或下一包。只在同一窗口仍有余量且 INT 低时重新寻址一次。
        const bool reused = window && selection.Reuse(esp_timer_get_time());
        const auto first = window ? read(reused) : TouchResult::Transfer;
        auto result = first;
        if (window && doit_s31::CanRetry(first, !gpio_get_level(kTouchIrq), remaining(), length)) {
            ++retries;
            result = read(false);
            if (result == TouchResult::Coordinates) ++recovered;
        }
        selection.Complete(reused, first, result, esp_timer_get_time());
        const bool coordinates = result == TouchResult::Coordinates;
        const bool ok = coordinates || result == TouchResult::Other;
        if (coordinates) {
            ++reports;
            for (auto& contact : report) {
                contact.x = uint32_t(contact.x) * (kWidth - 1) / (touch_width_ - 1);
                contact.y = uint32_t(contact.y) * (kHeight - 1) / (touch_height_ - 1);
            }
        }
        const uint32_t now_ms = esp_timer_get_time() / 1000;
        portENTER_CRITICAL(&touch_lock_);
        touch_failed_ = !ok;
        if (ok) touch_success_ms_ = now_ms;
        if (coordinates) {
            // Preserve every press/release edge while the compositor is busy.
            // A newer move can replace the last move for the same contacts.
            const size_t count = touch_pending_count_;
            if (count >= 2 && doit_s31::SameContacts(touch_pending_[count - 2], touch_pending_[count - 1]) &&
                doit_s31::SameContacts(touch_pending_[count - 1], report)) {
                touch_pending_[count - 1] = report;
            } else {
                if (count == touch_pending_.size()) {
                    touch_pending_count_ = 0;
                    touch_overflow_ = true;
                }
                touch_pending_[touch_pending_count_++] = report;
            }
        }
        portEXIT_CRITICAL(&touch_lock_);
        if (coordinates) xSemaphoreGive(input_ready_);
        if (!ok) ++errors;
    }
}

bool Board::Pointers() {
    for (unsigned id = 0; id < doit_s31::kTouchPointers; ++id) {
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
    for (unsigned id = 0; id < doit_s31::kTouchPointers; ++id) (void)samples_.Cancel(id);
}

void Board::Sd() {
    constexpr char path[] = CONFIG_PXA_MOUNT_POINT "/sdcard";
    const gpio_config_t power = {.pin_bit_mask = 1ULL << doit_s31::kSdPower, .mode = GPIO_MODE_OUTPUT};
    if (gpio_config(&power) != ESP_OK || gpio_set_level(gpio_num_t(doit_s31::kSdPower), 0) != ESP_OK) {
        ESP_LOGW(kTag, "SD card power GPIO could not be enabled");
        return;
    }
    vTaskDelay(pdMS_TO_TICKS(100));
    // Card detect is unconnected. Probe once, preserve contents on mount failure.
    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    host.slot = SDMMC_HOST_SLOT_0;
    host.max_freq_khz = SDMMC_FREQ_DEFAULT;
    // ESP32-S31 slot 0 uses the fixed IOMUX pins wired to the card socket.
    sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
    slot.width = 4;
    slot.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;
    const esp_vfs_fat_sdmmc_mount_config_t mount = {.format_if_mount_failed = false,
        .max_files = 8, .allocation_unit_size = 16384};
    sdmmc_card_t* card = nullptr;
    const auto result = esp_vfs_fat_sdmmc_mount(path, &host, &slot, &mount, &card);
    if (result == ESP_OK) {
        const auto registered = pxa_board::RegisterSdVolume(path, card);
        ESP_LOGI(kTag, "SDMMC0 volume at %s: %ld", path, long(registered));
        if (registered != PXA_STATUS_OK && esp_vfs_fat_sdcard_unmount(path, card) != ESP_OK)
            ESP_LOGW(kTag, "Failed to unmount unregistered SD card");
    } else ESP_LOGW(kTag, "SD card unavailable (%s); contents preserved", esp_err_to_name(result));
}

bool Board::SetRotation(uint8_t rotation) {
    if (rotation > 3 || !display_) return false;
    if (rotation == rotation_) return true;
    if (rotation && !rotation_pixels_) {
        rotation_pixels_ = static_cast<uint16_t*>(heap_caps_aligned_alloc(64, kBytes,
            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (!rotation_pixels_) return false;
    }

    while (pending_count_) { WaitScan(); CollectCompletions(); }
    CancelPointers();
    touch_blocked_ = touch_blocked_ || pressed_;
    portENTER_CRITICAL(&touch_lock_);
    if (touch_pending_count_) {
        // Keep the latest physical state and discard earlier gesture samples.
        touch_pending_[0] = touch_pending_[touch_pending_count_ - 1];
        touch_pending_count_ = 1;
        touch_blocked_ = true;
    }
    portEXIT_CRITICAL(&touch_lock_);
    for (auto* pointer : pointers_) lv_indev_reset(pointer, nullptr);
    if (takeover_) takeover_(takeover_context_);

    // LVGL and input use logical coordinates. The panel always scans native rows.
    rotation_ = rotation;
    uint16_t width, height;
    DisplaySize(&width, &height);
    lv_display_set_resolution(display_, width, height);
    lv_display_set_buffers(display_, rotation ? rotation_pixels_ : frames_[submitted_ ^ 1u],
        rotation ? nullptr : frames_[submitted_], kBytes, LV_DISPLAY_RENDER_MODE_FULL);
    if (!rotation) {
        heap_caps_free(rotation_pixels_);
        rotation_pixels_ = nullptr;
    }
    frame_valid_ = false;
    surface_dirty_ = true;
    xSemaphoreGive(input_ready_);
    return true;
}

bool Board::Wake() {
    const bool woke = !screen_on_;
    screen_on_ = true; ApplyBacklight();
    lv_display_trigger_activity(display_);
    return woke;
}
void Board::Input() {
    decltype(touch_pending_) reports;
    portENTER_CRITICAL(&touch_lock_);
    const size_t count = touch_pending_count_;
    std::copy_n(touch_pending_.begin(), count, reports.begin());
    touch_pending_count_ = 0;
    const bool overflow = touch_overflow_;
    touch_overflow_ = false;
    const bool failed = touch_failed_;
    const uint32_t success_ms = touch_success_ms_;
    portEXIT_CRITICAL(&touch_lock_);
    if (overflow) {
        CancelPointers(); physical_ = {}; pressed_ = false; touch_blocked_ = true;
    }
    for (size_t index = 0; index < count; ++index) ApplyTouch(reports[index]);
    if (failed && pressed_ && lv_tick_get() - success_ms >= 150) {
        CancelPointers(); physical_ = {}; pressed_ = false; touch_blocked_ = true;
        ESP_LOGW(kTag, "Touch read timed out; all fingers cancelled until release");
    }
}

void Board::ApplyTouch(const doit_s31::TouchReport& report) {
    const auto count = std::count_if(report.begin(), report.end(),
        [](const auto& p) { return p.pressed; });
    const auto previous_count = std::count_if(physical_.begin(), physical_.end(),
        [](const auto& p) { return p.pressed; });
    if (count != previous_count) {
        const auto first = std::find_if(report.begin(), report.end(), [](const auto& p) { return p.pressed; });
        ESP_LOGI(kTag, "Physical touch contacts: %u, first=%u,%u", unsigned(count),
            first == report.end() ? 0 : first->x, first == report.end() ? 0 : first->y);
    }
    const bool any = count != 0;
    if (any && !pressed_) {
        CancelPointers();
        if (takeover_) takeover_(takeover_context_);
        touch_blocked_ = Wake() || touch_blocked_;
    }
    if (any) Wake();
    else touch_blocked_ = false;
    if (!touch_blocked_) for (unsigned id = 0; id < report.size(); ++id) {
        const auto& p = report[id];
        const auto& previous = physical_[id];
        if (!p.pressed && !previous.pressed) continue;
        const auto& position = p.pressed ? p : previous;
        uint32_t x, y;
        pxa_display_native_to_logical(kWidth, kHeight, rotation_, position.x, position.y, &x, &y);
        if (!samples_.Push(id, x, y, p.pressed)) {
            CancelPointers(); touch_blocked_ = any; break;
        }
        lv_timer_ready(lv_indev_get_read_timer(pointers_[id]));
    }
    physical_ = report; pressed_ = any;
}
#if PXA_DOIT_S31_PANEL_DIAGNOSTICS
void Board::PanelDiagnosticDraw(uint16_t* output) {
    if (!diagnostic_pattern_) return;
    const uint16_t background = diagnostic_pattern_ == 2 ? 0x7bef : 0;
    std::fill_n(output, kPixels, background);
    if (diagnostic_pattern_ != 3) return;
    // 直接画在原生帧缓冲，排除触摸坐标和旋转影响。最左仅 1 行，
    // 最右 20 行。顶部出现红色或底部出现青色，先检查 VBP/VFP。
    for (int x = 0; x < kWidth; ++x) {
        for (int y = 0; y <= x / 24; ++y) {
            output[y*kWidth+x] = 0x07ff;
            output[(kHeight-1-y)*kWidth+x] = 0xf800;
        }
    }
    for (int y = 150; y < 650; ++y) for (int x = 40; x < 440; ++x) {
        uint16_t color = 0;
        // Sparse high-contrast bars leave large black regions for ghost checks.
        if ((y >= 180 && y < 188) || (y >= 350 && y < 366)) color = 0xffff;
        else if (y >= 520 && y < 580)
            color = x < 170 ? 0xf800 : x < 310 ? 0x07e0 : 0x001f;
        output[y*kWidth+x] = color;
    }
}
void Board::PanelDiagnosticKey(pxadb::TestControlKey key) {
    constexpr uint32_t clocks[] = {DOIT_S31_LCD_PCLK_HZ, 30000000, 24000000, 20000000};
    constexpr uint8_t lights[] = {75, 25, 5};
    switch (key) {
        case pxadb::TestControlKey::kVolumeUp:
            WaitScan();
            diagnostic_phase_ = !diagnostic_phase_;
            esp_rom_gpio_connect_out_signal(43, LCD_PCLK_PAD_OUT_IDX, diagnostic_phase_, false);
            break;
        case pxadb::TestControlKey::kVolumeDown: {
            const unsigned next = (diagnostic_clock_+1) % 4;
            if (esp_lcd_rgb_panel_set_pclk(panel_, clocks[next]) == ESP_OK) diagnostic_clock_ = next;
            break;
        }
        case pxadb::TestControlKey::kHome:
            diagnostic_pattern_ = (diagnostic_pattern_+1) % 4;
            break;
        case pxadb::TestControlKey::kBack:
            diagnostic_light_ = (diagnostic_light_+1) % 3;
            light_.SetPercent(lights[diagnostic_light_]); ApplyBacklight();
            break;
    }
    surface_dirty_ = true;
    Status();
    ESP_LOGW(kTag, "PANEL COMPARE: pclk=%lu phase_inverted=%u pattern=%u brightness=%u",
        (unsigned long)clocks[diagnostic_clock_], unsigned(diagnostic_phase_),
        diagnostic_pattern_, unsigned(light_.percent()));
}
#endif
void Board::Key(pxadb::TestControlKey key) {
    if (Wake() || !ui_) return;
#if PXA_DOIT_S31_PANEL_DIAGNOSTICS
    PanelDiagnosticKey(key);
    return;
#endif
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
        CollectCompletions();
#if PXA_DOIT_S31_PANEL_DIAGNOSTICS
        // Keep comparisons at a stable backlight without changing saved idle settings.
        lv_display_trigger_activity(display_);
#endif
        Input();
        if (surface_dirty_.exchange(false)) lv_obj_invalidate(lv_display_get_screen_active(display_));
        if (lv_tick_elaps(status_tick) >= 1000) {
            status_tick = lv_tick_get(); Status(); (void)pxa_board_performance_refresh();
        }
        if (lv_tick_elaps(scan_tick) >= 10000) {
            scan_tick = lv_tick_get();
            portENTER_CRITICAL(&scan_lock_);
            const auto stats = scan_clock_.TakeStats();
            portEXIT_CRITICAL(&scan_lock_);
            const auto millihz = stats.elapsed_us == 0 ? 0ul : static_cast<unsigned long>(
                uint64_t(stats.intervals) * 1000000000 / stats.elapsed_us);
            ESP_LOGI(kTag, "Scanout: vsync=%lu.%03lu Hz scans=%lu delayed=%lu max_gap_us=%lu surface_misses=%u",
                millihz / 1000, millihz % 1000,
                static_cast<unsigned long>(stats.scans), static_cast<unsigned long>(stats.delayed),
                static_cast<unsigned long>(stats.max_interval_us), missed_surfaces_);
            missed_surfaces_ = 0;
        }
        const uint32_t delay = lv_timer_handler();
        lv_unlock(); Unlock();
        (void)xSemaphoreTake(input_ready_, pdMS_TO_TICKS(std::max<uint32_t>(1, std::min<uint32_t>(delay, 10))));
    }
}
void Board::Attach(pxsys_standard_system_t* system, pxsys_reference_lvgl_t* ui) {
    system_ = system; ui_ = ui;
    // CreateSystem holds the display/LVGL locks, so DMA keeps scanning the
    // logo while the newly built desktop is waiting for its first refresh.
    const int64_t remaining = 1200000 - (esp_timer_get_time() - int64_t(boot_visible_us_));
    if (boot_visible_us_ && remaining > 0)
        vTaskDelay(pdMS_TO_TICKS((remaining + 999) / 1000));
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
    auto& wifi = pxa_wifi::Manager::GetInstance();
    const bool connected = wifi_ready_ && wifi.IsConnected();
    s.wifi_supported = wifi_ready_; s.wifi_enabled = wifi_ready_ && wifi_enabled_;
    s.network_connected = s.wifi_connected = connected;
    s.network_type = connected ? PXSYS_NETWORK_WIFI : PXSYS_NETWORK_NONE;
    const int rssi = connected ? wifi.GetRssi() : -100;
    s.network_signal_level = s.wifi_signal_level = !connected ? 0 : rssi >= -55 ? 4 : rssi >= -67 ? 3 : rssi >= -75 ? 2 : 1;
    (void)pxa_board_update_status(&s);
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
    if (!pixels || count < kPixels || !Lock(1500)) return false;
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
        uint16_t width, height;
        DisplaySize(&width, &height);
        doit_s31::RotateFrame(frames_[front_], pixels, kWidth, kHeight, (4 - rotation_.load()) & 3);
        if (info) {
            info->width = width; info->height = height; info->stride_bytes = width * 2;
            info->frame_id = completed_; info->completed_timestamp_us = completed_us_;
            info->source = "st7102-rgb-completed";
        }
    }
    const bool ready = frame_valid_;
    lv_unlock(); Unlock(); return ready;
}
bool Board::Diagnostics() {
    pxadb::TestControlAdapter adapter;
    adapter.context = this; adapter.width = kWidth; adapter.height = kHeight;
    adapter.max_pointers = doit_s31::kTouchPointers;
    adapter.display_size = [](void* c, uint16_t* width, uint16_t* height) {
        static_cast<Board*>(c)->DisplaySize(width, height);
    };
    adapter.route_pointer_down = [](void* c) {
        auto* b = static_cast<Board*>(c);
        if (!b->Lock(1000)) return false;
        lv_lock(); const bool accepted = !b->pressed_ && !b->Wake(); lv_unlock(); b->Unlock(); return accepted;
    };
    adapter.inject_pointer = [](void* c, uint8_t id, uint16_t x, uint16_t y, bool down) {
        auto* b = static_cast<Board*>(c);
        if (id >= doit_s31::kTouchPointers || !b->Lock(1000)) return false;
        uint16_t width, height;
        b->DisplaySize(&width, &height);
        const bool accepted = x < width && y < height && !b->pressed_ && b->samples_.Push(id, x, y, down);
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
    return result == ESP_OK || result == ESP_ERR_NOT_SUPPORTED;
}
// Includes the DMA scan clock and semaphore storage used by the cache-safe ISR.
DRAM_ATTR Board board;
const pxa_board_port_t port = {
    .struct_size = sizeof(pxa_board_port_t),
    .initialize = [](void*) { return board.Initialize(); },
    .display = [](void*) { return board.display(); },
    .display_profile = [](void*, pxsys_display_profile_t* p) {
        pxsys_display_profile_init(p, kWidth, kHeight);
        p->density_dpi = 240;
        p->shape = PXSYS_DISPLAY_SHAPE_RECTANGLE;
    },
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
    .supported_rotations = 0x0f,
    .set_display_rotation = [](void*, uint8_t rotation) { return board.SetRotation(rotation); },
    .wake_for_gamepad = [](void*) { return board.Wake(); },
};
}
void doit_s31::DeferControl() { board.DeferControl(); }

extern "C" bool pxa_board_register_selected(void) { return pxa_board_register(&port); }

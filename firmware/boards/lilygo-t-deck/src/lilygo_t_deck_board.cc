// SPDX-License-Identifier: MIT
// LilyGo T-Deck / T-Deck Plus. Written from the vendor's published pin map
// and the component datasheets; not yet verified on hardware.
#include "pxa_board.h"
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

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <cstdio>
#include <ctime>
#include <sys/stat.h>

#include <driver/gpio.h>
#include <driver/i2c_master.h>
#include <driver/sdspi_host.h>
#include <driver/spi_master.h>
#include <esp_heap_caps.h>
#include <esp_attr.h>
#include <esp_app_desc.h>
#include <esp_lcd_panel_io.h>
#include <esp_log.h>
#include <esp_littlefs.h>
#include <esp_partition.h>
#include <esp_lv_decoder.h>
#include <esp_netif_sntp.h>
#include <esp_timer.h>
#include <esp_vfs_fat.h>
#include <freertos/semphr.h>
#include <freertos/idf_additions.h>
#include <freertos/queue.h>
#include <pxa/pxa_esp_surface.h>
#include <pxa/pxa_host.h>
#include <pxa/pxa_esp_storage.h>
#include <pxa/pxa_esp_system_font.h>
#include <diskio_sdmmc.h>
#include <pxa_board_api.h>
#include <pxa_board_common/rgb_port.h>
#include <pxa_board_common/boot_screen.h>
#include <pxa_board_common/lcd_render_trace.h>
#include <pxadb/pxadb_service.h>
#include <pxadb_pointer_samples.h>
#include <sdmmc_cmd.h>
#include <pxa_wifi/manager.h>

// Kconfig omits disabled boolean symbols from sdkconfig.h.
#ifndef CONFIG_PXA_TDECK_LCD_INVERT
#define CONFIG_PXA_TDECK_LCD_INVERT 0
#endif

#ifndef CONFIG_PXA_TDECK_LCD_PSRAM_DMA_DIRECT
#define CONFIG_PXA_TDECK_LCD_PSRAM_DMA_DIRECT 0
#endif

namespace {
using namespace lilygo_t_deck;
constexpr char kTag[] = "lilygo_t_deck";
constexpr size_t kPixels = kWidth * kHeight;
constexpr size_t kFrameBytes = kPixels * sizeof(uint16_t);
// Present on core 1 while a decoder consumes the next packet on core 0. SPI submissions briefly outrank decoding, then wait on DMA.
constexpr UBaseType_t kPresentPriority = 5;
constexpr UBaseType_t kLcdPriority = kPresentPriority + 1;
constexpr size_t kOutputAlignment = 64;
// Reserve a full-frame SPI transfer for direct PSRAM DMA. Bound each color
// transfer to four lines when the driver needs an internal bounce buffer.
constexpr bool kDirectDma = CONFIG_PXA_TDECK_LCD_PSRAM_DMA_DIRECT;
constexpr size_t kDmaBytes = kDirectDma ? kFrameBytes : kNativeWidth * 4 * sizeof(uint16_t);
#if CONFIG_PXA_TDECK_LCD_FLIP_180
constexpr auto kRotation = LandscapeRotation::Deg90;
#else
constexpr auto kRotation = LandscapeRotation::Deg270;
#endif
constexpr auto kTouchRotation = kRotation;
constexpr char kPanelName[] = "ST7789 IPS";
constexpr char kCaptureSource[] = "st7789-native-completed";
static_assert(kFrameBytes % kOutputAlignment == 0);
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

bool TDeck::Initialize() {
    // GPIO10 switches the rail that feeds the keyboard, the trackball sensors,
    // the backlight driver, the SD socket and the amplifier. Raise it first
    // and park every chip select of the shared SPI bus before any transfer.
    constexpr int outputs[] = {kPeripheralPower, kLcdCs, kSdCs, kRadioCs};
    gpio_config_t output_config{};
    output_config.mode = GPIO_MODE_OUTPUT;
    for (const int pin : outputs) {
        output_config.pin_bit_mask |= UINT64_C(1) << pin;
        (void)gpio_set_level(gpio_num_t(pin), 1);
    }
    if (gpio_config(&output_config) != ESP_OK) return false;
    for (const int pin : outputs) (void)gpio_set_level(gpio_num_t(pin), 1);
    vTaskDelay(pdMS_TO_TICKS(120));
    if (!InitializeDisplay()) return false;
    ShowInitialFrame();
    // Touch and keyboard share one bus; the keyboard needs the 100 kHz device.
    i2c_master_bus_config_t i2c_config{};
    i2c_config.i2c_port = I2C_NUM_0;
    i2c_config.sda_io_num = gpio_num_t(kI2cSda);
    i2c_config.scl_io_num = gpio_num_t(kI2cScl);
    i2c_config.clk_source = I2C_CLK_SRC_DEFAULT;
    i2c_config.glitch_ignore_cnt = 7;
    i2c_config.flags.enable_internal_pullup = true;
    if (i2c_new_master_bus(&i2c_config, &i2c_) != ESP_OK) {
        ESP_LOGW(kTag, "I2C bus unavailable; touch and keyboard are disabled");
        i2c_ = nullptr;
    }
    if (!InitializeInput()) return false;
#if CONFIG_PXA_TDECK_TOUCH
    touch_ready_ = i2c_ && InitializeTouch();
    if (!touch_ready_)
        ESP_LOGW(kTag, "GT911 unavailable; trackball and keyboard navigation remain active");
#endif
    if (!RegisterInteraction()) ESP_LOGW(kTag, "Physical input description unavailable");
    // GPIO4 is an ADC1 channel, so sampling does not compete with Wi-Fi.
    if (xTaskCreatePinnedToCore([](void* context) {
            auto* self = static_cast<TDeck*>(context);
            if (!self->battery_.Initialize(CONFIG_PXA_TDECK_BATTERY_UPPER_KOHM,
                                            CONFIG_PXA_TDECK_BATTERY_LOWER_KOHM,
                                            CONFIG_PXA_TDECK_BATTERY_GAIN_PERMILLE,
                                            CONFIG_PXA_TDECK_BATTERY_OFFSET_MV)) {
                ESP_LOGW(kTag, "Battery ADC unavailable");
                vTaskDelete(nullptr);
                return;
            }
            for (;;) {
                self->battery_.Poll(uint32_t(esp_timer_get_time() / 1000));
                vTaskDelay(pdMS_TO_TICKS(2000));
            }
        }, "tdeck_battery", 3072, this, 1, nullptr, 0) != pdPASS)
        ESP_LOGW(kTag, "Battery worker unavailable");
    // Own the LVGL clock and timer loop for the custom SPI display. The
    // monotonic clock also keeps input timestamps and idle policy in one domain.
#ifdef PXA_TDECK_INLINE_DRAW_ACTIVE
    constexpr uint32_t ui_stack_size = CONFIG_LV_DRAW_THREAD_STACK_SIZE;
#else
    constexpr uint32_t ui_stack_size = 12288;
#endif
    if (xTaskCreatePinnedToCore([](void* context) {
            auto* self = static_cast<TDeck*>(context);
            ESP_LOGI(kTag, "LVGL loop started, core=%d tick=%lu",
                     xPortGetCoreID(), static_cast<unsigned long>(lv_tick_get()));
            self->ui_task_.store(xTaskGetCurrentTaskHandle(), std::memory_order_release);
            bool first = true;
            for (;;) {
                uint32_t delay = 5;
                if (self->LockDisplay(20)) {
                    if (first) ESP_LOGI(kTag, "Entering first LVGL timer handler");
                    lv_lock();
                    self->PollPresentation();
                    lv_unlock();
                    delay = std::min(lv_timer_handler(), uint32_t(10));
                    if (first) ESP_LOGI(kTag, "First LVGL timer handler returned");
                    first = false;
                    self->UnlockDisplay();
                }
                // A new Surface wakes presentation immediately instead of waiting
                // for a second 16 ms LVGL polling timer.
                ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(std::max(delay, uint32_t(1))));
            }
        }, "tdeck_lvgl", ui_stack_size, this, kPresentPriority, nullptr, 1) != pdPASS) return false;
    // Product LittleFS has already mounted. Nest the removable volume below
    // it so the existing Files UI and PXADB can access /sdcard without a new
    // storage ABI or replacing installed apps, fonts and private saves.
    if (!InitializeSd()) ESP_LOGW(kTag, "No usable SD card; internal PXA storage remains available");
    audio_ready_ = audio_.Initialize();
    if (!audio_ready_) ESP_LOGW(kTag, "MAX98357A output unavailable");
    wifi_ready_ = InitializeWifi();
    if (!wifi_ready_) ESP_LOGW(kTag, "Wi-Fi unavailable");
    ESP_LOGI(kTag, "%s: 320x240 %s, keyboard, trackball, SD over SPI, GT911=%s",
             kName, kPanelName, touch_ready_ ? "ready" : "unavailable");
    return true;
}

bool TDeck::RegisterInteraction() {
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
    const unsigned contacts = PhysicalTouchContacts(
        touch_ready_, touch_pointers_[0] != nullptr, touch_pointers_[1] != nullptr);
#if CONFIG_PXA_TDECK_TOUCH
    constexpr bool touch_enabled = true;
#else
    constexpr bool touch_enabled = false;
#endif
    static const auto descriptor = InteractionDescription(app->project_name,
        app->version, build_id.data(), touch_enabled, contacts);
    return pxa_host_interaction_register(&descriptor);
}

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

bool TDeck::InitializeSd() {
    const auto* board=pxa_board_current();
    const bool primary=CONFIG_PXA_STORAGE_PARTITION_LABEL[0] &&
        (esp_littlefs_mounted(CONFIG_PXA_STORAGE_PARTITION_LABEL) ||
         (board && board->initialize_before_storage && esp_partition_find_first(
             ESP_PARTITION_TYPE_DATA,ESP_PARTITION_SUBTYPE_DATA_LITTLEFS,CONFIG_PXA_STORAGE_PARTITION_LABEL)));
    const char* mount=primary?CONFIG_PXA_MOUNT_POINT "/sdcard":CONFIG_PXA_MOUNT_POINT;
    if(primary && mkdir(mount,0775)!=0 && errno!=EEXIST && errno!=ENOENT)return false;
    // The card shares SPI2 with the display; the SPI master arbitrates the
    // bus between the two devices.
    sdmmc_host_t host = SDSPI_HOST_DEFAULT();
    host.slot = SPI2_HOST;
    host.max_freq_khz = CONFIG_PXA_TDECK_SD_CLOCK_KHZ;
    sdspi_device_config_t slot = SDSPI_DEVICE_CONFIG_DEFAULT();
    slot.host_id = SPI2_HOST;
    slot.gpio_cs = gpio_num_t(kSdCs);
    const esp_vfs_fat_sdmmc_mount_config_t config = {
        .format_if_mount_failed = false, .max_files = 8, .allocation_unit_size = 16 * 1024,
    };
    sdmmc_card_t* card = nullptr;
    // Retry slowly only when a card answered: an empty socket is probed once.
    static bool responded;
    responded = false;
    host.do_transaction = [](int handle, sdmmc_command_t* command) {
        const esp_err_t result = sdspi_host_do_transaction(handle, command);
        if (result == ESP_OK) responded = true;
        return result;
    };
    auto error = esp_vfs_fat_sdspi_mount(mount, &host, &slot, &config, &card);
    if (error != ESP_OK && responded && host.max_freq_khz > 800) {
        ESP_LOGW(kTag, "SD mount at %d kHz: %s; retrying at 800 kHz",
                 host.max_freq_khz, esp_err_to_name(error));
        host.max_freq_khz = 800;
        error = esp_vfs_fat_sdspi_mount(mount, &host, &slot, &config, &card);
    }
    if (error != ESP_OK) {
        ESP_LOGW(kTag, "SD mount: %s (card is never auto-formatted)", esp_err_to_name(error));
        // Keep the socket deselected so it cannot disturb the display.
        (void)gpio_set_direction(gpio_num_t(kSdCs), GPIO_MODE_OUTPUT);
        (void)gpio_set_level(gpio_num_t(kSdCs), 1);
        return false;
    }
    card->host.do_transaction = sdspi_host_do_transaction;
    ESP_LOGI(kTag, "SD mounted at %s: %llu MiB, SPI %d kHz", mount,
             static_cast<unsigned long long>(card->csd.capacity) * card->csd.sector_size / (1024 * 1024),
             card->real_freq_khz);
    char drive[8];
    std::snprintf(drive, sizeof(drive), "%u:", unsigned(ff_diskio_get_pdrv_card(card)));
    DWORD free_clusters = 0;
    FATFS* filesystem = nullptr;
    uint32_t allocation_unit = 0;
    if (f_getfree(drive, &free_clusters, &filesystem) == FR_OK && filesystem) {
#if FF_MAX_SS != FF_MIN_SS
        allocation_unit = uint32_t(filesystem->csize) * filesystem->ssize;
#else
        allocation_unit = uint32_t(filesystem->csize) * FF_MIN_SS;
#endif
    }
    uint64_t total = 0, free = 0;
    const bool space_known = esp_vfs_fat_info(mount, &total, &free) == ESP_OK;
    const auto storage = pxa_esp_storage_register_fat(mount, "SD card", &card->cid,
        sizeof(card->cid), total, free, space_known ? 3 : 0, allocation_unit);
    if (storage != PXA_STATUS_OK)
        ESP_LOGW(kTag, "SD data volume registration: %ld", long(storage));
    else {
        const auto media = pxa_esp_storage_select_app_media(mount);
        if (media != PXA_STATUS_OK)
            ESP_LOGW(kTag, "Fixed app media volume: %ld", long(media));
        ESP_LOGI(kTag, "SD metadata ready at %lu ms", static_cast<unsigned long>(esp_log_timestamp()));
        // The card is removable: never give up the font in internal storage.
        if (pxa_esp_system_font_prepare(mount, false))
            ESP_LOGI(kTag, "Verified system font: %s", pxa_esp_system_font_path());
    }
    return true;
}

// A released pointer has no new input for LVGL. Keep normal timer mode so
// held contacts repeat, and DOWN/UP samples queued together drain in order.
void WakePointer(lv_indev_t* pointer) {
    if (!pointer) return;
    auto* timer = lv_indev_get_read_timer(pointer);
    if (lv_timer_get_paused(timer)) {
        lv_timer_resume(timer);
        lv_timer_ready(timer);
    }
}

void TDeck::WakeRemotePointers() {
    if (!remote_pointer_wakes_.load(std::memory_order_relaxed)) return;
    const auto mask = remote_pointer_wakes_.exchange(0, std::memory_order_acquire);
    for (unsigned id = 0; id < kDebugPointers; ++id)
        if (mask & (1u << id)) WakePointer(remote_pointers_[id]);
}

// Called with the display lock held. Additional diagnostic fingers are lazy.
bool TDeck::CreateRemotePointer(uint8_t id) {
    if (id >= kDebugPointers) return false;
    if (remote_pointers_[id]) return true;
    auto* pointer = lv_indev_create();
    if (!pointer) return false;
    lv_indev_set_type(pointer, LV_INDEV_TYPE_POINTER);
    lv_indev_set_disp(pointer, display_);
    lv_indev_set_driver_data(pointer, this);
    lv_indev_set_user_data(pointer, reinterpret_cast<void*>(static_cast<uintptr_t>(id)));
    lv_indev_set_read_cb(pointer, [](lv_indev_t* device, lv_indev_data_t* data) {
        auto* self = static_cast<TDeck*>(lv_indev_get_driver_data(device));
        const auto id = static_cast<uint8_t>(reinterpret_cast<uintptr_t>(lv_indev_get_user_data(device)));
        bool more = false;
        portENTER_CRITICAL(&self->remote_lock_);
        const auto sample = self->remote_samples_.Read(id, more);
        portEXIT_CRITICAL(&self->remote_lock_);
        if (sample.pressed) self->touch_mode_ = true;
        if (sample.cancel) lv_indev_wait_release(device);
        data->point = {sample.x, sample.y};
        data->timestamp = lv_tick_get();
        data->state = sample.pressed ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
        data->continue_reading = more;
        if (!sample.pressed && !more) lv_timer_pause(lv_indev_get_read_timer(device));
    });
    lv_timer_set_period(lv_indev_get_read_timer(pointer), 5);
    remote_pointers_[id] = pointer;
    return true;
}

bool TDeck::InitializeInput() {
    if (!trackball_.Initialize()) ESP_LOGW(kTag, "Trackball unavailable");
    if (i2c_ && !keyboard_.Initialize(i2c_)) ESP_LOGW(kTag, "Keyboard unavailable");
    remote_keys_ = xQueueCreate(8, sizeof(pxadb::TestControlKey));
    if (!remote_keys_ || !LockDisplay(1000)) return false;
    lv_lock();
    const bool remote_ready = CreateRemotePointer(0);
    auto* poll = lv_timer_create([](lv_timer_t* timer) {
        static_cast<TDeck*>(lv_timer_get_user_data(timer))->PollInput();
    }, 5, this);
    auto* status = lv_timer_create([](lv_timer_t* timer) {
        static_cast<TDeck*>(lv_timer_get_user_data(timer))->PublishStatus();
    }, 1000, this);
    const bool navigation_ready = navigation_.Initialize(display_);
    navigation_.SetTextActivation(this, [](void* context, lv_obj_t* object) {
        auto* self = static_cast<TDeck*>(context);
        if (self->ui_) (void)pxsys_reference_lvgl_key_activate(self->ui_, object);
    });
    lv_unlock();
    UnlockDisplay();
    return remote_ready && poll && status && navigation_ready;
}

bool TDeck::InitializeTouch() {
    if (!touch_.Initialize(i2c_) || !LockDisplay(1000)) return false;
    lv_lock();
    bool ready = true;
    for (uint8_t id = 0; id < 2; ++id) {
        auto* pointer = lv_indev_create();
        if (!pointer) { ready = false; break; }
        touch_pointers_[id] = pointer;
        lv_indev_set_type(pointer, LV_INDEV_TYPE_POINTER);
        lv_indev_set_disp(pointer, display_);
        lv_indev_set_driver_data(pointer, this);
        lv_indev_set_user_data(pointer, reinterpret_cast<void*>(uintptr_t(id)));
        lv_indev_set_read_cb(pointer, [](lv_indev_t* device, lv_indev_data_t* data) {
            auto* self = static_cast<TDeck*>(lv_indev_get_driver_data(device));
            const auto id = uint8_t(reinterpret_cast<uintptr_t>(lv_indev_get_user_data(device)));
            bool more = false;
            const auto sample = self->touch_samples_.Read(id, more);
            if (sample.cancel) lv_indev_wait_release(device);
            data->point = {sample.x, sample.y};
            data->timestamp = lv_tick_get();
            data->state = sample.pressed ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
            data->continue_reading = more;
            if (!sample.pressed && !more) lv_timer_pause(lv_indev_get_read_timer(device));
        });
        lv_timer_set_period(lv_indev_get_read_timer(pointer), 5);
    }
    if (!ready) for (auto*& pointer : touch_pointers_) {
        if (pointer) lv_indev_delete(pointer);
        pointer = nullptr;
    }
    touch_success_tick_ = lv_tick_get();
    lv_unlock();
    UnlockDisplay();
    return ready;
}

void TDeck::CancelTouch() {
    for (uint8_t id = 0; id < 2; ++id) {
        (void)touch_samples_.Cancel(id);
        if (touch_pointers_[id]) {
            lv_indev_wait_release(touch_pointers_[id]);
            WakePointer(touch_pointers_[id]);
        }
    }
}

void TDeck::PollTouch(uint32_t now) {
    if (!touch_ready_ || now - touch_tick_ < 10) return;
    touch_tick_ = now;
    TouchReport report;
    bool fresh = false;
    if (!touch_.Read(kTouchRotation, touch_pressed_, report, fresh)) {
        if (now - touch_success_tick_ >= 100 && touch_pressed_) {
            ESP_LOGW(kTag, "Touch report timeout; cancelling physical contacts");
            CancelTouch();
            touch_slots_ = {};
            touch_points_ = {};
            touch_pressed_ = false;
            touch_blocked_ = true;
        }
        return;
    }
    touch_success_tick_ = now;
    if (fresh) touch_fresh_tick_ = now;
    else {
        // The controller completes a scan about every 10 ms while a finger is
        // down. Treat a longer silence as a lift it failed to report.
        if (!touch_pressed_ || now - touch_fresh_tick_ < 80) return;
        report = {};
    }
    touch_pressed_ = report.count != 0;
    if (!touch_pressed_) touch_blocked_ = false;
    const auto points = touch_slots_.Update(report);
    for (uint8_t slot = 0; slot < 2; ++slot) {
        const auto& previous = touch_points_[slot];
        const auto& next = points[slot];
        if (!touch_blocked_ && (previous.pressed || next.pressed)) WakePointer(touch_pointers_[slot]);
        if (previous.pressed && (!next.pressed || previous.id != next.id)) {
            if (!touch_blocked_) (void)touch_samples_.Push(slot, previous.x, previous.y, false);
            ESP_LOGI(kTag, "Touch UP slot=%u id=%u x=%u y=%u", slot, previous.id, previous.x, previous.y);
        }
        if (next.pressed) {
            if (!previous.pressed || previous.id != next.id)
                ESP_LOGI(kTag, "Touch DOWN slot=%u id=%u x=%u y=%u", slot, next.id, next.x, next.y);
            if (!touch_blocked_ && !touch_samples_.Push(slot, next.x, next.y, true)) {
                CancelTouch();
                touch_blocked_ = true;
            }
        }
    }
    touch_points_ = points;
}

// The keyboard types into the text field that has focus, through the same LVGL
// edit and value-changed path as the on-screen input method.
lv_obj_t* FocusedTextArea(lv_obj_t* root) {
    if (!root || !lv_obj_is_visible(root) || lv_obj_has_state(root, LV_STATE_DISABLED))
        return nullptr;
    if (lv_obj_check_type(root, &lv_textarea_class) && lv_obj_has_state(root, LV_STATE_FOCUSED))
        return root;
    const uint32_t count = lv_obj_get_child_count(root);
    for (uint32_t i = 0; i < count; ++i)
        if (auto* found = FocusedTextArea(lv_obj_get_child(root, int32_t(i)))) return found;
    return nullptr;
}

void TDeck::HandleKey(uint8_t key) {
    if (key == kKeyAltC) {
        navigation_.Cancel();
        if (ui_) (void)pxsys_reference_lvgl_home(ui_);
        return;
    }
    auto* text = FocusedTextArea(lv_display_get_layer_top(display_));
    if (!text) text = FocusedTextArea(lv_display_get_screen_active(display_));
    if (text) {
        // The widget edits, reports the change, and turns Enter on a one-line
        // field into READY, exactly as it does for the on-screen keyboard.
        uint32_t code = key == kKeyEnter ? uint32_t(LV_KEY_ENTER) :
            key == kKeyBackspace ? uint32_t(LV_KEY_BACKSPACE) : key;
        if (key == kKeyEnter || key == kKeyBackspace || (key >= 0x20 && key < 0x7f))
            lv_obj_send_event(text, LV_EVENT_KEY, &code);
        return;
    }
    if (key == kKeyBackspace) {
        navigation_.Cancel();
        Back();
        return;
    }
    pulses_.Queue(ControllerKey(key, focus_mode_));
}

void TDeck::PollInput() {
    const bool screen_was_off = !screen_on_;
    const uint32_t now = lv_tick_get();
    WakeRemotePointers();
    PollTouch(now);
    uint8_t key = keyboard_.Poll(now);
    // Rolling the ball produces pulses, not levels: completed steps become
    // short D-pad presses. Only the click is a switch that can be held.
    static constexpr uint32_t roll_buttons[LilygoTDeckTrackball::kDirections] = {
        Up, Down, Left, Right};
    bool rolled = false;
    for (int direction = 0; direction < LilygoTDeckTrackball::kDirections; ++direction) {
        uint32_t steps = steps_[direction].Update(
            trackball_.Take(LilygoTDeckTrackball::Direction(direction)),
            CONFIG_PXA_TDECK_TRACKBALL_STEP_EDGES, now);
        rolled |= steps != 0;
        for (; steps; --steps) pulses_.Queue(roll_buttons[direction]);
    }
    const uint32_t raw = trackball_.Pressed() ? uint32_t(A) : 0;
    const bool device_input = raw || key || rolled;
    const uint32_t physical = (device_input ? 1u : 0) |
        (touch_pressed_ || touch_samples_.active() ? 1u << 31 : 0);
    physical_active_.store(physical != 0);
    if (physical && !previous_raw_) {
        remote_controller_.store(0);
        portENTER_CRITICAL(&remote_lock_);
        remote_samples_.Clear();
        portEXIT_CRITICAL(&remote_lock_);
        for (auto* pointer : remote_pointers_) if (pointer) {
            lv_indev_wait_release(pointer);
            WakePointer(pointer);
        }
        if (takeover_) takeover_(takeover_context_);
    }
    previous_raw_ = physical;
    if (touch_pressed_) {
        touch_mode_ = true;
        navigation_.Cancel();
    } else if (device_input) touch_mode_ = false;
    if (wake_requested_.exchange(false)) {
        screen_on_ = true;
        ApplyBacklight();
        lv_display_trigger_activity(display_);
    }
    pxadb::TestControlKey remote_key;
    while (xQueueReceive(remote_keys_, &remote_key, 0) == pdTRUE) {
        switch (remote_key) {
            case pxadb::TestControlKey::kBack:
                Back(); break;
            case pxadb::TestControlKey::kHome:
                if (ui_) (void)pxsys_reference_lvgl_home(ui_);
                break;
            case pxadb::TestControlKey::kVolumeUp:
                SetVolume(uint8_t(std::min(int(audio_.volume()) + 5, 100))); break;
            case pxadb::TestControlKey::kVolumeDown:
                SetVolume(uint8_t(std::max(int(audio_.volume()) - 5, 0))); break;
        }
    }
    const uint32_t buttons = debounce_.Update(raw, now) | pulses_.Update(now);
    const uint32_t remote = remote_controller_.load();
    const bool external_gamepad = pxa_host_external_controller_connected();
    const uint32_t gamepad_buttons = external_gamepad ? 0 :
        buttons | ((remote & (1u << 17)) ? remote & 4095u : 0);
    if (gamepad_buttons && !touch_pressed_) touch_mode_ = false;
    if (screen_was_off && (gamepad_buttons || key || touch_pressed_)) {
        screen_on_ = true;
        ApplyBacklight();
        swallow_until_release_ = true;
        // The key press or roll that woke the screen is not delivered.
        pulses_.Clear();
        key = 0;
        touch_blocked_ = touch_pressed_;
        CancelTouch();
        lv_display_trigger_activity(display_);
    }
    gamepad_consumed_ = !external_gamepad && !swallow_until_release_ &&
        pxsys_reference_lvgl_handle_gamepad(ui_, gamepad_buttons);
    if (swallow_until_release_ || gamepad_consumed_) {
        // A finger joining the wake-up key sequence must also be consumed.
        if ((swallow_until_release_ || gamepad_buttons) &&
            (touch_pressed_ || touch_samples_.active())) {
            touch_blocked_ = touch_pressed_;
            CancelTouch();
        }
        if (gamepad_buttons == 0 && !touch_pressed_) swallow_until_release_ = false;
        navigation_.Cancel();
        if (gamepad_consumed_ || screen_was_off || gamepad_buttons)
            navigation_.Update(nullptr, false, 0, now);
        previous_delivered_ = 0;
        ReportController(0, now);
        return;
    }
    if (key) HandleKey(key);
    if (gamepad_buttons || key) lv_display_trigger_activity(display_);
    // Touch-only polls need neither a fresh LVGL layout nor a controller
    // focus scan. Resolve the scope again before processing any pad input.
    const bool touch_only = touch_mode_ && !gamepad_buttons;
    auto* scope = touch_only ? nullptr : NavigationScope();
    if (touch_only) navigation_.SetInputActive(false);
    const bool focus_mode = touch_only ? focus_mode_ :
        !external_gamepad && NativeNavigation(scope != nullptr,
            pxa_host_accepts_controller_input(), pxa_esp_surface_has_visible_surface());
    uint32_t delivered = gamepad_buttons;
    if (focus_mode != focus_mode_) {
        focus_mode_ = focus_mode;
        // Never turn input aimed at the previous UI into a click on the next.
        pulses_.Clear();
        swallow_until_release_ = gamepad_buttons != 0;
        delivered = 0;
        navigation_.Cancel();
    }
    if (focus_mode && (delivered & B) && !(previous_delivered_ & B)) {
        navigation_.Cancel();
        Back();
        scope = NavigationScope();
    }
    previous_delivered_ = delivered;
    navigation_.Update(scope, focus_mode && !touch_mode_, swallow_until_release_ ? 0 : delivered, now);
    ReportController(focus_mode ? 0 : delivered, now);
    if (!backlight_started_ && frame_ready_.load(std::memory_order_acquire)) {
        backlight_started_ = true;
        ApplyBacklight();
    }
}

lv_obj_t* TDeck::NavigationScope() const {
    navigation_.SetInputActive(!pxa_host_external_controller_connected() && !touch_mode_);
    // Native modal chrome takes priority over the runtime-managed PXA IME.
    auto* scope = ui_ ? pxsys_reference_lvgl_key_navigation_scope(ui_) : nullptr;
    return navigation_.ResolveScope(scope ? scope :
        static_cast<lv_obj_t*>(pxa_host_input_method_navigation_root()));
}

void TDeck::Back() {
    if (navigation_.ClosePopup()) return;
    auto* ime_root = pxa_host_input_method_navigation_root();
    if (ime_root && ime_root == NavigationScope()) {
        navigation_.Cancel();
        if (pxa_host_dismiss_input_method()) return;
    }
    if (ui_) (void)pxsys_reference_lvgl_back(ui_);
    else (void)pxa_host_runtime_back();
}

void TDeck::ReportController(uint32_t report, uint32_t now) {
    const uint32_t remote = remote_controller_.load();
    bool connected = true;
    if (remote & (1u << 16)) {
        connected = (remote & (1u << 17)) != 0;
        report = remote & 4095u;
    }
    if (gamepad_consumed_ || swallow_until_release_ || focus_mode_) report = 0;
    // Retry failed queue submissions and periodically refresh complete state,
    // including zero, so app startup/resume never inherits stale held keys.
    if (report == reported_buttons_ && connected == reported_connected_) {
        if (now - report_tick_ < 50) return;
        if (!pxa_host_accepts_controller_input()) {
            report_tick_ = now;
            return;
        }
    }
    if (pxa_host_post_controller_state(0, connected, report)) {
        reported_buttons_ = report;
        reported_connected_ = connected;
        report_tick_ = now;
    }
}

bool TDeck::ConfigureDiagnostics() {
    pxadb::TestControlAdapter adapter;
    adapter.physical_input_state = [](void* context, pxadb::TestControlInputState* state) {
        if (!state) return false;
        auto* self = static_cast<TDeck*>(context);
        // Rolls and keys are momentary; the click is the only held switch.
        state->physical_buttons = self->trackball_.Pressed() ? uint32_t(A) : 0;
        state->physical_active = self->physical_active_.load();
        return true;
    };
    adapter.context = this;
    adapter.width = kWidth; adapter.height = kHeight;
    adapter.max_pointers = kDebugPointers;
    adapter.route_pointer_down = [](void* context) {
        auto* self = static_cast<TDeck*>(context);
        self->wake_requested_.store(true);
        return !self->physical_active_.load();
    };
    adapter.inject_pointer = [](void* context, uint8_t id, uint16_t x, uint16_t y, bool pressed) {
        auto* self = static_cast<TDeck*>(context);
        if (id >= kDebugPointers || x >= kWidth || y >= kHeight || self->physical_active_.load()) return false;
        if (!self->remote_pointers_[id]) {
            if (!self->LockDisplay(1000)) return false;
            lv_lock();
            const bool ready = self->CreateRemotePointer(id);
            lv_unlock();self->UnlockDisplay();
            if (!ready) return false;
        }
        portENTER_CRITICAL(&self->remote_lock_);
        const bool accepted = !self->physical_active_.load() &&
            self->remote_samples_.Push(id, x, y, pressed);
        portEXIT_CRITICAL(&self->remote_lock_);
        if (accepted) self->remote_pointer_wakes_.fetch_or(1u << id, std::memory_order_release);
        return accepted;
    };
    adapter.cancel_pointer = [](void* context, uint8_t id) {
        auto* self = static_cast<TDeck*>(context);
        portENTER_CRITICAL(&self->remote_lock_);
        const bool accepted = self->remote_samples_.Cancel(id);
        portEXIT_CRITICAL(&self->remote_lock_);
        if (accepted) self->remote_pointer_wakes_.fetch_or(1u << id, std::memory_order_release);
        return accepted;
    };
    adapter.route_key = [](void* context, pxadb::TestControlKey key) {
        auto* self = static_cast<TDeck*>(context);
        return xQueueSend(self->remote_keys_, &key, 0) == pdTRUE;
    };
    adapter.inject_controller = [](void* context, uint8_t controller,
                                    bool connected, uint32_t buttons) {
        auto* self = static_cast<TDeck*>(context);
        if (controller || buttons > 4095 || self->physical_active_.load()) return false;
        self->remote_controller_.store((1u << 16) |
            (connected ? (1u << 17) : 0) | buttons);
        self->wake_requested_.store(true);
        return true;
    };
    adapter.cancel_controller = [](void* context) {
        static_cast<TDeck*>(context)->remote_controller_.store(0);
    };
    adapter.set_input_takeover_callback = [](void* context, pxadb::TestControlTakeoverCallback callback, void* argument) {
        auto* self = static_cast<TDeck*>(context);
        if (!self->LockDisplay(1000)) return;
        lv_lock();
        self->takeover_ = callback; self->takeover_context_ = argument;
        lv_unlock(); self->UnlockDisplay();
    };
    adapter.capture_rgb565 = [](void* context, uint16_t* pixels, size_t count, bool after_present,
                                pxadb::TestControlCaptureInfo* info) {
        auto* self = static_cast<TDeck*>(context);
        if (!info) return false;
        if (after_present) {
            if (!self->LockDisplay(1000)) return false;
            lv_lock();
            const uint32_t before = self->completed_frames_.load();
            self->refresh_.BeginDiagnosticInvalidation();
            lv_obj_invalidate(lv_display_get_screen_active(self->display_));
            self->refresh_.EndDiagnosticInvalidation();
            lv_unlock(); self->UnlockDisplay();
            const TickType_t started = xTaskGetTickCount();
            while (self->completed_frames_.load() == before) {
                if (xTaskGetTickCount() - started > pdMS_TO_TICKS(1000)) return false;
                vTaskDelay(pdMS_TO_TICKS(5));
            }
        }
        return self->Capture(pixels, count, info);
    };
    adapter.presentation_fps_x10 = [](void*) {
        return pxa_board_performance_refresh();
    };
    const auto result = pxadb::ConfigureTestControl(&adapter);
    return result == ESP_OK || result == ESP_ERR_NOT_SUPPORTED;
}

bool TDeck::InitializeWifi() {
    wifi_enabled_.store(pxa_board_wifi_get_enabled());
    auto& wifi = pxa_wifi::Manager::GetInstance();
    wifi.SetEventCallback([this](pxa_wifi::Event event) {
        if (event == pxa_wifi::Event::Connected && sntp_ready_) (void)esp_netif_sntp_start();
    });
    pxa_wifi::Config config;
    config.ssid_prefix = "LilyGo-T-Deck";
    if (!wifi.Initialize(config)) return false;
    esp_sntp_config_t time = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
    time.start = false;
    time.wait_for_sync = false;
    sntp_ready_ = esp_netif_sntp_init(&time) == ESP_OK;
    if (wifi_enabled_.load()) wifi.StartStation();
    ESP_LOGI(kTag, "Wi-Fi startup switch: %s", wifi_enabled_.load() ? "on" : "off (NVS)");
    return true;
}

bool TDeck::SetWifi(bool enabled) {
    if (!wifi_ready_) return false;
    if (!pxa_board_wifi_set_enabled(enabled)) return false;
    wifi_enabled_.store(enabled);
    auto& wifi = pxa_wifi::Manager::GetInstance();
    if (enabled) wifi.StartStation();
    else { wifi.StopConfigAp(); wifi.StopStation(); }
    PublishStatus();
    return true;
}

void TDeck::AttachSystem(pxsys_standard_system_t* system, pxsys_reference_lvgl_t* ui) {
    system_ = system;
    ui_ = ui;
    boot_screen_.Hide();
    if (ui_) {
        (void)pxsys_reference_lvgl_set_lock_changed_callback(ui_, this, [](void* context, bool locked) {
            auto* self = static_cast<TDeck*>(context);
            pxa_esp_surface_set_display_unlocked(!locked);
            (void)pxa_host_set_display_interactive(!locked);
            // PollInput cancels navigation after the current LVGL event has
            // returned; unlocking can itself originate from an Enter event.
            self->pulses_.Clear();
            self->swallow_until_release_ = true;
        });
    }
    PublishStatus();
}

void TDeck::SetVolume(uint8_t value) {
    audio_.SetVolume(value);
    // Persist through the integration status observer before another hotkey
    // can restart/power off the board; the one-second poll is too late.
    PublishStatus();
    ESP_LOGI(kTag, "Volume applied: %u%%", unsigned(audio_.volume()));
}

void TDeck::PublishStatus() {
    if (!system_) return;
    static bool reported = false;
    if (!reported) {
        reported = true;
        ESP_LOGI(kTag, "System attached: LCD flushes=%lu completed=%lu",
                 static_cast<unsigned long>(flush_count_),
                 static_cast<unsigned long>(completed_frames_.load()));
    }
    pxsys_system_status_snapshot_t status;
    pxsys_system_status_snapshot_init(&status);
    const auto battery = battery_.Get();
    status.battery_valid = battery.valid;
    status.battery_percent = battery.percent;
    // The board has no charger status line: external power and charging stay
    // unreported instead of being guessed from the battery voltage.
    status.volume_supported = audio_ready_;
    status.volume_percent = audio_.volume();
    status.brightness_supported = 1;
    status.brightness_percent = backlight_.percent();
    auto& wifi = pxa_wifi::Manager::GetInstance();
    const bool connected = wifi_ready_ && wifi.IsConnected();
    status.wifi_supported = wifi_ready_;
    status.wifi_enabled = wifi_ready_ && wifi_enabled_.load();
    status.wifi_connected = status.network_connected = connected;
    status.network_type = connected ? PXSYS_NETWORK_WIFI : PXSYS_NETWORK_NONE;
    const int rssi = connected ? wifi.GetRssi() : -100;
    status.wifi_signal_level = status.network_signal_level =
        !connected ? 0 : rssi >= -55 ? 4 : rssi >= -67 ? 3 : rssi >= -75 ? 2 : 1;
    (void)pxa_board_update_status(&status);
    (void)pxsys_system_status_service_update(pxsys_standard_system_status(system_), &status);
}

TDeck g_board;
const pxa_board_port_t kPort = {
    .struct_size = sizeof(pxa_board_port_t),
    .initialize = [](void*) { return g_board.Initialize(); },
    .display = [](void*) { return g_board.display(); },
    .display_profile = [](void*, pxsys_display_profile_t* output) {
        if (!output) return;
        pxsys_display_profile_init(output, kWidth, kHeight);
        output->density_dpi = CONFIG_PXA_TDECK_DENSITY_DPI;
        output->shape = PXSYS_DISPLAY_SHAPE_RECTANGLE;
        output->safe_insets = {0, 0, 0, 0};
    },
    .set_network_enabled = [](void*, pxsys_network_type_t type, uint8_t enabled) {
        return type == PXSYS_NETWORK_WIFI && g_board.SetWifi(enabled)
            ? PXSYS_STATUS_OK : PXSYS_STATUS_UNSUPPORTED;
    },
    .set_level = [](void*, pxsys_level_control_t control, uint8_t percent) {
        if (control == PXSYS_LEVEL_CONTROL_VOLUME) g_board.SetVolume(percent);
        else if (control == PXSYS_LEVEL_CONTROL_BRIGHTNESS) g_board.SetBrightness(percent);
        else return PXSYS_STATUS_UNSUPPORTED;
        return PXSYS_STATUS_OK;
    },
    .performance_get = [](void*, pxsys_reference_performance_option_t option) {
        return pxa_board_performance_get(option);
    },
    .performance_set = [](void*, pxsys_reference_performance_option_t option, bool enabled) {
        return pxa_board_performance_set(option, enabled);
    },
    .system_ready = [](void*, pxsys_standard_system_t* system, pxsys_reference_lvgl_t* ui) {
        g_board.AttachSystem(system, ui);
    },
    .show_initial_frame = [](void*) { g_board.ShowInitialFrame(); },
    .configure_diagnostics = [](void*) { return g_board.ConfigureDiagnostics(); },
    .capture_displayed_rgb565 = [](void*, uint16_t* pixels, size_t count) { return g_board.Capture(pixels, count); },
    .set_idle_dim = [](void*, bool enabled, uint8_t percent) { g_board.SetIdleDim(enabled, percent); },
    .idle_screen_off = [](void*) { g_board.ScreenOff(); },
    .lock_display = [](void*, uint32_t timeout_ms) { return g_board.LockDisplay(timeout_ms); },
    .unlock_display = [](void*) { g_board.UnlockDisplay(); },
    .wake_for_gamepad = [](void*) { return g_board.WakeForGamepad(); },
};
}

extern "C" bool pxa_board_register_selected(void) { return pxa_board_register(&kPort); }

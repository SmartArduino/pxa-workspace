#include "esp32s31_korvo_1_hardware.h"

#include "esp32s31_korvo_1_config.h"
#include "esp32s31_korvo_1_adc_calibration.h"
#include "esp32s31_korvo_1_pxa_surface.h"
#include "korvo_lvgl_accel.h"
#include <pxa_board_common/display_completion.h>
#include "korvo_ws2812.h"
#include <esp_rom_sys.h>
#include <led_strip.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <ctime>
#include <string>

#include <driver/i2c_master.h>
#include <driver/ppa.h>
#include <esp_adc/adc_oneshot.h>
#include <esp_lcd_panel_rgb.h>
#include <esp_lcd_touch_gt1151.h>
#include <esp_lvgl_port.h>
#include <esp_log.h>
#include <esp_netif_sntp.h>
#include <pxa/pxa_esp_surface.h>
#include <pxa/pxa_host.h>
#include <pxa/pxa_board_port.h>
#include <pxsys/standard_system.h>
#include <pxsys/reference_lvgl.h>
#include <src/core/lv_refr_private.h>
#include <src/display/lv_display_private.h>
#include <src/misc/lv_area_private.h>
#include <pxa_wifi/manager.h>

namespace {
constexpr char kTag[] = "korvo_hw";
constexpr int kTouchPollMs = 6;
uint32_t lvgl_tick_offset_ms;

uint32_t LvglMonotonicTick() {
    return static_cast<uint32_t>(esp_timer_get_time() / 1000) + lvgl_tick_offset_ms;
}

void UseMonotonicLvglClock(lv_timer_t*) {
    const uint32_t previous_tick = lv_tick_get();
    const esp_err_t stopped = lvgl_port_stop();
    if (stopped == ESP_OK) {
        lvgl_tick_offset_ms = previous_tick - static_cast<uint32_t>(esp_timer_get_time() / 1000);
        lv_tick_set_cb(LvglMonotonicTick);
    }
    // The port stop API also pauses LVGL timers. Resume the handler with
    // its monotonic clock, or with the port clock if stopping failed.
    lv_timer_enable(true);
}

constexpr size_t kFrameBufferBytes =
    KORVO_DISPLAY_WIDTH * KORVO_DISPLAY_HEIGHT * sizeof(uint16_t);
constexpr int kPerformanceOverlayLeft =
    (KORVO_DISPLAY_WIDTH - PXA_BOARD_PERFORMANCE_OVERLAY_WIDTH) / 2;
constexpr lv_area_t kPerformanceOverlay = {
    kPerformanceOverlayLeft, 0,
    kPerformanceOverlayLeft + PXA_BOARD_PERFORMANCE_OVERLAY_WIDTH - 1,
    PXA_BOARD_PERFORMANCE_OVERLAY_HEIGHT - 1,
};

void MergeNearbyInvalidations(lv_display_t* display) {
    // One slightly larger region avoids another complete LVGL traversal.
    // Bound the additional raster work for small, distant updates.
    for (uint32_t i = 0; i < display->inv_p; ++i) {
        if (display->inv_area_joined[i]) continue;
        auto& area = display->inv_areas[i];
        for (uint32_t j = i + 1; j < display->inv_p; ++j) {
            if (display->inv_area_joined[j]) continue;
            const auto& other = display->inv_areas[j];
            lv_area_t joined, overlap;
            lv_area_join(&joined, &area, &other);
            int32_t pixels = lv_area_get_size(&area) + lv_area_get_size(&other);
            if (lv_area_intersect(&overlap, &area, &other))
                pixels -= lv_area_get_size(&overlap);
            if (lv_area_get_size(&joined) - pixels > std::min<int32_t>(1536, pixels / 8))
                continue;
            area = joined;
            display->inv_area_joined[j] = true;
        }
    }
}
constexpr std::array<gpio_num_t, 16> kRgbDataPins = {
    KORVO_LCD_D0, KORVO_LCD_D1, KORVO_LCD_D2, KORVO_LCD_D3,
    KORVO_LCD_D4, KORVO_LCD_D5, KORVO_LCD_D6, KORVO_LCD_D7,
    KORVO_LCD_D8, KORVO_LCD_D9, KORVO_LCD_D10, KORVO_LCD_D11,
    KORVO_LCD_D12, KORVO_LCD_D13, KORVO_LCD_D14, KORVO_LCD_D15,
};

uint8_t SignalLevel(int rssi) {
    if (rssi >= -55) return 4;
    if (rssi >= -67) return 3;
    if (rssi >= -75) return 2;
    if (rssi >= -85) return 1;
    return 0;
}

enum KorvoButton {
    kVolumeUp,
    kVolumeDown,
    kMode,
    kSet,
    kButtonCount,
};

struct KorvoAdcButtonDriver {
    button_driver_t base;
    adc_oneshot_unit_handle_t adc;
    uint16_t min_mv;
    uint16_t max_mv;
};

constexpr uint16_t kRangesMv[kButtonCount][2] = {
    {160, 600}, {600, 1080}, {1080, 1605}, {1605, 1935},
};

KorvoAdcButtonDriver kAdcButtonDrivers[kButtonCount];
KorvoNavigationKey set_key, mode_key;

uint8_t ReadKorvoAdcButton(button_driver_t* driver) {
    auto* button = reinterpret_cast<KorvoAdcButtonDriver*>(driver);
    uint32_t raw_sum = 0;
    int raw = 0;
    for (int sample = 0; sample < 4; ++sample) {
        if (adc_oneshot_read(button->adc, ADC_CHANNEL_0, &raw) != ESP_OK)
            return BUTTON_INACTIVE;
        raw_sum += static_cast<uint32_t>(raw);
    }
    int millivolts = 0;
    if (esp32s31_korvo_1_adc_raw_to_mv(
            ADC_UNIT_1, static_cast<int>(raw_sum / 4), &millivolts) != ESP_OK)
        return BUTTON_INACTIVE;
    if (button == &kAdcButtonDrivers[kSet] || button == &kAdcButtonDrivers[kMode]) {
        auto& key = button == &kAdcButtonDrivers[kSet] ? set_key : mode_key;
        const bool released = millivolts < kRangesMv[kVolumeUp][0] ||
                              millivolts > kRangesMv[kSet][1];
        if (!key.ready(released, esp_timer_get_time())) return BUTTON_INACTIVE;
    }
    return millivolts >= button->min_mv && millivolts <= button->max_mv
               ? BUTTON_ACTIVE
               : BUTTON_INACTIVE;
}
}

void Esp32S31Korvo1InitializeSd();
bool Esp32S31Korvo1InitializeVision(i2c_master_bus_handle_t bus);

namespace {
void KeepRgbIndicatorOff() {
    // Also clear a latched color when only the application image was updated.
    korvo_ws2812_drive_low();
    esp_rom_delay_us(300);
    led_strip_handle_t indicator = nullptr;
    const led_strip_config_t strip_config = {
        .strip_gpio_num = KORVO_RGB_LED,
        .max_leds = 1,
        .led_pixel_format = LED_PIXEL_FORMAT_GRB,
        .led_model = LED_MODEL_WS2812,
        .flags = {.invert_out = false},
    };
    const led_strip_rmt_config_t strip_rmt = {
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = 10 * 1000 * 1000,
        .flags = {.with_dma = false},
    };
    esp_err_t err = led_strip_new_rmt_device(&strip_config, &strip_rmt, &indicator);
    if (err == ESP_OK) {
        err = led_strip_clear(indicator);
        // Keep the pad driven low while the RMT driver releases its GPIO.
        korvo_ws2812_drive_low();
        gpio_ll_hold_en(&GPIO, KORVO_RGB_LED);
        const esp_err_t released = led_strip_del(indicator);
        if (released != ESP_OK) ESP_LOGW(kTag, "LED RMT cleanup: %s", esp_err_to_name(released));
    }
    korvo_ws2812_drive_low();
    gpio_ll_hold_en(&GPIO, KORVO_RGB_LED);
    const bool held = gpio_ll_is_digital_io_hold(&GPIO, KORVO_RGB_LED);
    const int level = gpio_ll_get_level(&GPIO, KORVO_RGB_LED);
    if (err == ESP_OK && held && level == 0)
        ESP_LOGI(kTag, "WS2812 black frame sent, GPIO37 reads low with pad hold enabled");
    else
        ESP_LOGW(kTag, "WS2812 clear=%s GPIO37=%d hold=%d", esp_err_to_name(err), level, held);
}
}

bool Esp32S31Korvo1Hardware::Initialize() {
    KeepRgbIndicatorOff();
    if (!InitializeI2c() || !InitializeDisplay()) return false;
    ShowInitialFrame();
    Esp32S31Korvo1InitializeSd();
    if (!Esp32S31Korvo1InitializeVision(i2c_bus_)) ESP_LOGW(kTag, "Camera application interface unavailable");
    if (!InitializeTouch()) ESP_LOGW(kTag, "Continuing without GT1151 touch");
    if (!InitializeButtons()) ESP_LOGW(kTag, "Continuing without ADC buttons");
    audio_initialized_.store(audio_.Initialize(i2c_bus_));
    if (!audio_initialized_.load()) ESP_LOGW(kTag, "Continuing without ES8389 audio");
    if (!InitializeWifi()) ESP_LOGW(kTag, "Continuing without Wi-Fi");

    const esp_timer_create_args_t timer_config = {
        .callback = StatusTimer,
        .arg = this,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "korvo_status",
        .skip_unhandled_events = true,
    };
    if (esp_timer_create(&timer_config, &status_timer_) != ESP_OK ||
        esp_timer_start_periodic(status_timer_, 1000 * 1000) != ESP_OK) {
        ESP_LOGW(kTag, "System status timer is unavailable");
    }
    return true;
}

void Esp32S31Korvo1Hardware::AttachSystem(
    pxsys_standard_system_t* system, pxsys_reference_lvgl_t* reference_ui) {
    system_ = system;
    reference_ui_ = reference_ui;
    boot_screen_.Hide();
    if (reference_ui_ != nullptr) {
        (void)pxsys_reference_lvgl_set_lock_changed_callback(
            reference_ui_, this,
            [](void*, bool locked) {
                const bool interactive = !locked;
                pxa_esp_surface_set_display_unlocked(interactive);
                (void)pxa_host_set_display_interactive(interactive);
            });
    }
    PublishStatus();
}

void Esp32S31Korvo1Hardware::SetWifiEnabled(bool enabled) {
    if (!wifi_initialized_.load()) return;
    if (wifi_enabled_.exchange(enabled) == enabled) return;
    auto& wifi = pxa_wifi::Manager::GetInstance();
    if (enabled) {
        wifi.StartStation();
    } else {
        wifi.StopConfigAp();
        wifi.StopStation();
    }
    ScheduleStatusUpdate();
}

void Esp32S31Korvo1Hardware::SetVolume(uint8_t percent) {
    audio_.SetVolume(percent);
    ScheduleStatusUpdate();
}

bool Esp32S31Korvo1Hardware::InitializeWifi() {
    pxa_wifi::Config config;
    config.ssid_prefix = "S31-Korvo-1";
    config.station_for_picker = true;
    auto& wifi = pxa_wifi::Manager::GetInstance();
    wifi.SetEventCallback([this](pxa_wifi::Event event) {
        if (event == pxa_wifi::Event::Connected && time_sync_initialized_.load()) {
            const esp_err_t result = esp_netif_sntp_start();
            if (result != ESP_OK)
                ESP_LOGW(kTag, "Unable to start time sync: %s",
                         esp_err_to_name(result));
        }
        if (event == pxa_wifi::Event::Connected || event == pxa_wifi::Event::Disconnected ||
            event == pxa_wifi::Event::ConfigModeEnter || event == pxa_wifi::Event::ConfigModeExit) {
            ScheduleStatusUpdate();
        }
    });
    if (!wifi.Initialize(config)) return false;
    esp_sntp_config_t time_config =
        ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
    time_config.start = false;
    time_config.wait_for_sync = false;
    time_config.sync_cb = [](struct timeval*) {
        ESP_LOGI(kTag, "System time synchronized");
    };
    const esp_err_t time_result = esp_netif_sntp_init(&time_config);
    time_sync_initialized_.store(time_result == ESP_OK);
    if (time_result != ESP_OK)
        ESP_LOGW(kTag, "Unable to initialize time sync: %s",
                 esp_err_to_name(time_result));
    wifi_initialized_.store(true);
    wifi.StartStation();
    return true;
}

bool Esp32S31Korvo1Hardware::InitializeButtons() {
    const adc_oneshot_unit_init_cfg_t unit_config = {
        .unit_id = ADC_UNIT_1,
    };
    if (adc_oneshot_new_unit(&unit_config, &button_adc_) != ESP_OK) return false;
    const adc_oneshot_chan_cfg_t channel_config = {
        .atten = ADC_ATTEN_DB_0,
        .bitwidth = ADC_BITWIDTH_DEFAULT,
    };
    if (adc_oneshot_config_channel(button_adc_, ADC_CHANNEL_0, &channel_config) != ESP_OK ||
        esp32s31_korvo_1_adc_calibration_init(
            button_adc_, ADC_UNIT_1, ADC_CHANNEL_0) != ESP_OK)
        return false;

    constexpr uint16_t kCentersMv[kButtonCount] = {380, 820, 1340, 1870};
    const button_config_t button_config = {
        .long_press_time = 1200,
        .short_press_time = 0,
    };
    for (size_t index = 0; index < kButtonCount; ++index) {
        auto& driver = kAdcButtonDrivers[index];
        driver.base.get_key_level = ReadKorvoAdcButton;
        driver.adc = button_adc_;
        driver.min_mv = kRangesMv[index][0];
        driver.max_mv = kRangesMv[index][1];
        if (iot_button_create(&button_config, &driver.base, &buttons_[index]) != ESP_OK)
            return false;
        ESP_LOGI(kTag, "ADC button %u centered at %u mV", static_cast<unsigned>(index),
                 kCentersMv[index]);
    }

    iot_button_register_cb(buttons_[kVolumeUp], BUTTON_PRESS_DOWN, nullptr,
                           [](void*, void* context) {
                               auto* self = static_cast<Esp32S31Korvo1Hardware*>(context);
                               if (!pxa_host_captures_volume_keys() ||
                                   !pxa_host_post_key(PXA_HOST_KEY_VOLUME_UP))
                                   self->AdjustVolume(10);
                           }, this);
    iot_button_register_cb(buttons_[kVolumeUp], BUTTON_PRESS_UP, nullptr,
                           [](void*, void*) {
                               if (pxa_host_captures_volume_keys())
                                   (void)pxa_host_post_key(PXA_HOST_KEY_VOLUME_UP_RELEASED);
                           }, this);
    iot_button_register_cb(buttons_[kVolumeDown], BUTTON_PRESS_DOWN, nullptr,
                           [](void*, void* context) {
                               auto* self = static_cast<Esp32S31Korvo1Hardware*>(context);
                               if (!pxa_host_captures_volume_keys() ||
                                   !pxa_host_post_key(PXA_HOST_KEY_VOLUME_DOWN))
                                   self->AdjustVolume(-10);
                           }, this);
    iot_button_register_cb(buttons_[kVolumeDown], BUTTON_PRESS_UP, nullptr,
                           [](void*, void*) {
                               if (pxa_host_captures_volume_keys())
                                   (void)pxa_host_post_key(PXA_HOST_KEY_VOLUME_DOWN_RELEASED);
                           }, this);
    const auto nav_down = [](void* handle, void* context) {
        auto* self = static_cast<Esp32S31Korvo1Hardware*>(context);
        auto& key = handle == self->buttons_[kSet] ? set_key : mode_key;
        key.press(esp_timer_get_time());
    };
    const auto nav_up = [](void* handle, void* context) {
        auto* self = static_cast<Esp32S31Korvo1Hardware*>(context);
        const bool is_set = handle == self->buttons_[kSet];
        auto& key = is_set ? set_key : mode_key;
        const auto button = is_set ? KorvoNavigationButton::Set : KorvoNavigationButton::Mode;
        const auto action = key.release(button, esp_timer_get_time());
        if (action != KorvoNavigationAction::None) (void)self->QueueNavigation(action);
    };
    for (const auto index : {kSet, kMode}) {
        if (iot_button_register_cb(buttons_[index], BUTTON_PRESS_DOWN, nullptr, nav_down, this) != ESP_OK ||
            iot_button_register_cb(buttons_[index], BUTTON_PRESS_UP, nullptr, nav_up, this) != ESP_OK)
            return false;
    }
    return true;
}

void Esp32S31Korvo1Hardware::AdjustVolume(int delta) {
    const int target = std::clamp(static_cast<int>(volume()) + delta, 0, 100);
    SetVolume(static_cast<uint8_t>(target));
}

namespace {
template <auto Navigate>
void NavigateOnLvgl(void* context) {
    lv_display_trigger_activity(nullptr);
    (void)Navigate(static_cast<pxsys_reference_lvgl_t*>(context));
}
}

bool Esp32S31Korvo1Hardware::QueueNavigation(KorvoNavigationAction action) {
    lv_async_cb_t callback;
    switch (action) {
        case KorvoNavigationAction::Back: callback = NavigateOnLvgl<pxsys_reference_lvgl_back>; break;
        case KorvoNavigationAction::Home: callback = NavigateOnLvgl<pxsys_reference_lvgl_home>; break;
        case KorvoNavigationAction::Recents: callback = NavigateOnLvgl<pxsys_reference_lvgl_show_recents>; break;
        default: return false;
    }
    lv_lock();
    const bool queued = reference_ui_ != nullptr &&
        lv_async_call(callback, reference_ui_) == LV_RESULT_OK;
    lv_unlock();
    return queued;
}

bool Esp32S31Korvo1Hardware::InitializeI2c() {
    const i2c_master_bus_config_t config = {
        .i2c_port = KORVO_I2C_PORT,
        .sda_io_num = KORVO_I2C_SDA,
        .scl_io_num = KORVO_I2C_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .flags = {.enable_internal_pullup = true},
    };
    return i2c_new_master_bus(&config, &i2c_bus_) == ESP_OK;
}

bool Esp32S31Korvo1Hardware::InitializeDisplay() {
    esp_lcd_rgb_panel_config_t panel_config = {
        .clk_src = LCD_CLK_SRC_DEFAULT,
        .timings = {
            .pclk_hz = KORVO_DISPLAY_PIXEL_CLOCK_HZ,
            .h_res = KORVO_DISPLAY_WIDTH,
            .v_res = KORVO_DISPLAY_HEIGHT,
            .hsync_pulse_width = 1,
            .hsync_back_porch = 40,
            .hsync_front_porch = 20,
            .vsync_pulse_width = 1,
            .vsync_back_porch = 10,
            .vsync_front_porch = 5,
            .flags = {.pclk_active_neg = true},
        },
        .data_width = 16,
        .in_color_format = LCD_COLOR_FMT_RGB565,
        .num_fbs = 3,
        .dma_burst_size = 64,
        .hsync_gpio_num = KORVO_LCD_HSYNC,
        .vsync_gpio_num = KORVO_LCD_VSYNC,
        .de_gpio_num = KORVO_LCD_DE,
        .pclk_gpio_num = KORVO_LCD_PCLK,
        .disp_gpio_num = GPIO_NUM_NC,
        .flags = {.fb_in_psram = true},
    };
    for (gpio_num_t& pin : panel_config.data_gpio_nums) pin = GPIO_NUM_NC;
    for (size_t i = 0; i < kRgbDataPins.size(); ++i) panel_config.data_gpio_nums[i] = kRgbDataPins[i];
    if (esp_lcd_new_rgb_panel(&panel_config, &panel_) != ESP_OK ||
        esp_lcd_panel_reset(panel_) != ESP_OK || esp_lcd_panel_init(panel_) != ESP_OK) return false;

    if (esp_lcd_rgb_panel_get_frame_buffer(
            panel_, 3, &frame_buffers_[0], &frame_buffers_[1],
            &frame_buffers_[2]) != ESP_OK ||
        frame_buffers_[0] == nullptr || frame_buffers_[1] == nullptr ||
        frame_buffers_[2] == nullptr)
        return false;
    const ppa_client_config_t sync_ppa_config = {
        .oper_type = PPA_OPERATION_SRM,
        .max_pending_trans_num = 1,
        .data_burst_length = PPA_DATA_BURST_LENGTH_128,
    };
    if (ppa_register_client(&sync_ppa_config, &sync_ppa_client_) != ESP_OK) {
        sync_ppa_client_ = nullptr;
        ESP_LOGW(kTag, "PPA framebuffer sync unavailable; using CPU copies");
    }
    frame_done_sem_ =
        xSemaphoreCreateBinaryWithCaps(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (frame_done_sem_ == nullptr) return false;

    const esp_lcd_rgb_panel_event_callbacks_t callbacks = {
        .on_frame_buf_complete = OnFrameBufferComplete,
    };
    if (esp_lcd_rgb_panel_register_event_callbacks(panel_, &callbacks, this) != ESP_OK)
        return false;

    const lvgl_port_cfg_t port_config = {
        .task_priority = LV_DRAW_THREAD_PRIO,
#ifdef PXA_KORVO_INLINE_DRAW_ACTIVE
        .task_stack = CONFIG_LV_DRAW_THREAD_STACK_SIZE,
#else
        .task_stack = 12288,
#endif
        // Core 1 provides PIE for the renderer. Wi-Fi and the parallel PXA
        // raster worker run on Core 0.
        .task_affinity = 1,
        .task_max_sleep_ms = 100,
#ifdef PXA_KORVO_INLINE_DRAW_ACTIVE
        // On S31, internal DMA RAM is DRAM and supports PIE context saves.
        // IDF's reserved DMA pool does not advertise MALLOC_CAP_SIMD.
        .task_stack_caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT | MALLOC_CAP_DMA,
#else
        .task_stack_caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT,
#endif
        .timer_period_ms = 2,
    };
    if (lvgl_port_init(&port_config) != ESP_OK) return false;
    // The port task is already running. Keep it out until the display has
    // its flush callbacks and dark boot content, rather than flushing white.
    if (!lvgl_port_lock(2000)) return false;
    lv_lock();
    struct DisplaySetupGuard {
        ~DisplaySetupGuard() { lv_unlock(); lvgl_port_unlock(); }
    } display_setup_guard;

    // The port starts its tick timer on the display task after init returns.
    // Switch clocks from that task after the port timer exists.
    if (lv_timer_t* clock = lv_timer_create(UseMonotonicLvglClock, 1, nullptr))
        lv_timer_set_repeat_count(clock, 1);
    constexpr size_t kDrawBufferBytes =
        KORVO_DISPLAY_WIDTH * KORVO_DISPLAY_HEIGHT * sizeof(uint16_t);
    display_ = lv_display_create(KORVO_DISPLAY_WIDTH, KORVO_DISPLAY_HEIGHT);
    if (display_ == nullptr) return false;
    lv_display_set_color_format(display_, LV_COLOR_FORMAT_RGB565);
    const esp_err_t decoder_error = esp_lv_decoder_init(&image_decoder_);
    if (decoder_error != ESP_OK) {
        ESP_LOGE(kTag, "Failed to initialize image decoder: %s",
                 esp_err_to_name(decoder_error));
        return false;
    }
    ESP_LOGI(kTag, "esp_lv_decoder initialized");
    /* The RGB driver initially scans fb0. Start LVGL on fb1 and rotate through
     * fb2 before returning to fb0, so one frame can render while the previous
     * submitted frame waits for the panel to release its buffer. */
    if (lv_draw_buf_init(&draw_buffers_[0], KORVO_DISPLAY_WIDTH,
                         KORVO_DISPLAY_HEIGHT, LV_COLOR_FORMAT_RGB565,
                         LV_STRIDE_AUTO, frame_buffers_[1],
                         kDrawBufferBytes) != LV_RESULT_OK ||
        lv_draw_buf_init(&draw_buffers_[1], KORVO_DISPLAY_WIDTH,
                         KORVO_DISPLAY_HEIGHT, LV_COLOR_FORMAT_RGB565,
                         LV_STRIDE_AUTO, frame_buffers_[2],
                         kDrawBufferBytes) != LV_RESULT_OK ||
        lv_draw_buf_init(&draw_buffers_[2], KORVO_DISPLAY_WIDTH,
                         KORVO_DISPLAY_HEIGHT, LV_COLOR_FORMAT_RGB565,
                         LV_STRIDE_AUTO, frame_buffers_[0],
                         kDrawBufferBytes) != LV_RESULT_OK)
        return false;
    lv_display_set_draw_buffers(display_, &draw_buffers_[0],
                                &draw_buffers_[1]);
    lv_display_set_3rd_draw_buffer(display_, &draw_buffers_[2]);
    lv_display_set_render_mode(display_, LV_DISPLAY_RENDER_MODE_DIRECT);
    latest_frame_buffer_ = frame_buffers_[0];
    stale_frames_[1].Fill();
    stale_frames_[2].Fill();
    /* One task list per refresh. Extra tiles repeat the whole object-tree walk
     * (the dominant cost with bitmap text) while the raster phase stays small. */
    lv_display_set_tile_cnt(display_, 1);
    korvo_lvgl_accel_init();
    lv_display_set_user_data(display_, this);
    lv_display_set_flush_cb(display_, FlushDisplay);
    lv_display_add_event_cb(display_, OnDisplayEvent, LV_EVENT_ALL, this);
    if (!korvo_pxa_surface::Install(display_, panel_, frame_done_sem_,
                                    &frame_done_us_low_,
                                    OnDirectScanoutTransition, this)) {
        ESP_LOGW(kTag, "Continuing without PXA Surface presentation");
    }
    boot_screen_.Show(display_);
    return display_ != nullptr;
}

void Esp32S31Korvo1Hardware::ShowInitialFrame() {
    if (!display_ || !lvgl_port_lock(2000)) return;
    lv_lock();
    if (boot_frame_visible_) boot_screen_.Hide();
    lv_obj_invalidate(lv_display_get_screen_active(display_));
    lv_refr_now(display_);
    const bool presented = WaitForPendingFrame();
    if (!boot_frame_visible_ && presented) {
        boot_frame_visible_ = true;
        ESP_LOGI(kTag, "Boot frame visible at %lu ms", static_cast<unsigned long>(esp_log_timestamp()));
    }
    lv_unlock();
    lvgl_port_unlock();
}

void Esp32S31Korvo1Hardware::RecordRenderTime(uint32_t duration_us) {
    ++perf_render_count_;
    perf_render_total_us_ += duration_us;
    perf_render_max_us_ = std::max(perf_render_max_us_, duration_us);
}

void Esp32S31Korvo1Hardware::RecordDrawTime(uint32_t duration_us) {
    ++perf_draw_count_;
    perf_draw_total_us_ += duration_us;
    perf_draw_max_us_ = std::max(perf_draw_max_us_, duration_us);
}

void Esp32S31Korvo1Hardware::RecordPresentTime(uint32_t flush_us,
                                                uint32_t vsync_us,
                                                bool vsync_ready) {
    ++perf_flushes_;
    perf_flush_total_us_ += flush_us;
    perf_vsync_total_us_ += vsync_us;
    perf_flush_max_us_ = std::max(perf_flush_max_us_, flush_us);
    perf_vsync_max_us_ = std::max(perf_vsync_max_us_, vsync_us);
    if (!vsync_ready) ++perf_vsync_timeouts_;
}

void Esp32S31Korvo1Hardware::RecordFrame() {
    const int64_t now_us = esp_timer_get_time();
    if (perf_report_started_us_ == 0) perf_report_started_us_ = now_us;
    ++perf_frames_;
    if (now_us - perf_report_started_us_ < 1000 * 1000) return;

    const uint32_t render_average_us = perf_render_count_ == 0 ? 0 :
        static_cast<uint32_t>(perf_render_total_us_ / perf_render_count_);
    const uint32_t draw_average_us = perf_draw_count_ == 0 ? 0 :
        static_cast<uint32_t>(perf_draw_total_us_ / perf_draw_count_);
    const uint32_t flush_average_us = perf_flushes_ == 0 ? 0 :
        static_cast<uint32_t>(perf_flush_total_us_ / perf_flushes_);
    const uint32_t vsync_average_us = perf_flushes_ == 0 ? 0 :
        static_cast<uint32_t>(perf_vsync_total_us_ / perf_flushes_);
    const uint32_t sync_count = perf_sync_ppa_count_ + perf_sync_cpu_count_;
    const uint32_t sync_average_us = sync_count == 0 ? 0 :
        static_cast<uint32_t>(perf_sync_total_us_ / sync_count);
    ESP_LOGI(kTag,
             "PERF frame=%u flush=%u render=%u/%u ms draw=%u/%u ms sync=ppa%u/cpu%u %u/%u ms fb=%u/%u ms vsync=%u/%u ms timeout=%u",
             perf_frames_, static_cast<uint32_t>(perf_flushes_),
             render_average_us / 1000, perf_render_max_us_ / 1000,
             draw_average_us / 1000, perf_draw_max_us_ / 1000,
             perf_sync_ppa_count_, perf_sync_cpu_count_,
             sync_average_us / 1000, perf_sync_max_us_ / 1000,
             flush_average_us / 1000, perf_flush_max_us_ / 1000,
             vsync_average_us / 1000, perf_vsync_max_us_ / 1000,
             perf_vsync_timeouts_);
#if PXA_KORVO_LVGL_DIAGNOSTICS
    ESP_LOGI(kTag, "PERF damage frames=%u draw_rects=%u writeback_rows=%u repair_bytes=%u",
             perf_frames_, perf_draw_rects_, perf_writeback_rows_, perf_repair_bytes_);
    perf_draw_rects_ = 0;
    perf_writeback_rows_ = 0;
    perf_repair_bytes_ = 0;
#endif
    perf_report_started_us_ = now_us;
    perf_frames_ = 0;
    korvo_lvgl_accel_log();
    perf_flushes_ = 0;
    perf_render_count_ = 0;
    perf_draw_count_ = 0;
    perf_sync_ppa_count_ = 0;
    perf_sync_cpu_count_ = 0;
    perf_vsync_timeouts_ = 0;
    perf_render_total_us_ = 0;
    perf_draw_total_us_ = 0;
    perf_sync_total_us_ = 0;
    perf_flush_total_us_ = 0;
    perf_vsync_total_us_ = 0;
    perf_render_max_us_ = 0;
    perf_draw_max_us_ = 0;
    perf_sync_max_us_ = 0;
    perf_flush_max_us_ = 0;
    perf_vsync_max_us_ = 0;
}

size_t Esp32S31Korvo1Hardware::FrameBufferIndex(const void* pixels) const {
    return static_cast<size_t>(std::find(std::begin(frame_buffers_),
                                         std::end(frame_buffers_), pixels) -
                               std::begin(frame_buffers_));
}

void Esp32S31Korvo1Hardware::IncludeCacheRows(int first, int last) {
    cache_first_row_ = std::min(cache_first_row_, first);
    cache_last_row_ = std::max(cache_last_row_, last);
}

void Esp32S31Korvo1Hardware::PrepareFrame() {
    auto* const pixels = lv_display_get_buf_active(display_)->data;
    const size_t index = FrameBufferIndex(pixels);
    if (index == stale_frames_.size()) return;

    MergeNearbyInvalidations(display_);
    auto missing = stale_frames_[index];
    rendered_damage_ = {};
    cache_first_row_ = KORVO_DISPLAY_HEIGHT;
    cache_last_row_ = -1;
    for (uint32_t i = 0; i < display_->inv_p; ++i) {
        if (display_->inv_area_joined[i]) continue;
        const auto& inv = display_->inv_areas[i];
        const FrameDamage::Area area{inv.x1, inv.y1, inv.x2, inv.y2};
        missing.ExcludeCovered(area);
        rendered_damage_.Include(area);
        IncludeCacheRows(inv.y1, inv.y2);
#if PXA_KORVO_LVGL_DIAGNOSTICS
        ++perf_draw_rects_;
#endif
    }

    // The active buffer was released before the last accepted flip. It may
    // be two frames old, so repair just the tiles pending on this buffer.
    missing.ForEachArea([&](FrameDamage::Area area) {
        CopyFrameBufferArea(latest_frame_buffer_, pixels, area);
    });
}

void Esp32S31Korvo1Hardware::CommitFrameDamage(size_t index) {
    for (size_t i = 0; i < stale_frames_.size(); ++i) {
        if (i == index) stale_frames_[i] = {};
        else stale_frames_[i].Include(rendered_damage_);
    }
}

void Esp32S31Korvo1Hardware::RetryFrame() {
    // LVGL advances the active draw buffer after the final flush callback.
    // Retain this buffer on failure: the other two can still belong to DMA.
    const size_t index = FrameBufferIndex(display_->buf_act->data);
    if (index < stale_frames_.size()) stale_frames_[index].Fill();
    if (display_->buf_act == display_->buf_1) display_->buf_act = display_->buf_3;
    else if (display_->buf_act == display_->buf_2) display_->buf_act = display_->buf_1;
    else display_->buf_act = display_->buf_2;
    retry_frame_ = true;
}

void Esp32S31Korvo1Hardware::CopyFrameBufferArea(
    const void* source_buffer, void* destination_buffer, FrameDamage::Area area) {
    const int64_t started_us = esp_timer_get_time();
    const uint32_t width = static_cast<uint32_t>(area.x2 - area.x1 + 1);
    const uint32_t height = static_cast<uint32_t>(area.y2 - area.y1 + 1);
    const size_t row_bytes = width * sizeof(uint16_t);
#if PXA_KORVO_LVGL_DIAGNOSTICS
    perf_repair_bytes_ += row_bytes * height;
#endif
    const bool full_rows = width == KORVO_DISPLAY_WIDTH;
    bool copied_by_ppa = false;
    // SRM invalidates entire destination rows. CPU copies preserve the
    // untouched pixels in narrow regions and cost less for short spans.
    if (sync_ppa_client_ != nullptr && full_rows && row_bytes * height >= 32 * 1024) {
        const ppa_srm_oper_config_t config = {
            .in = {.buffer = source_buffer,
                   .pic_w = KORVO_DISPLAY_WIDTH,
                   .pic_h = KORVO_DISPLAY_HEIGHT,
                   .block_w = width,
                   .block_h = height,
                   .block_offset_x = static_cast<uint32_t>(area.x1),
                   .block_offset_y = static_cast<uint32_t>(area.y1),
                   .srm_cm = PPA_SRM_COLOR_MODE_RGB565},
            .out = {.buffer = destination_buffer,
                    .buffer_size = kFrameBufferBytes,
                    .pic_w = KORVO_DISPLAY_WIDTH,
                    .pic_h = KORVO_DISPLAY_HEIGHT,
                    .block_offset_x = static_cast<uint32_t>(area.x1),
                    .block_offset_y = static_cast<uint32_t>(area.y1),
                    .srm_cm = PPA_SRM_COLOR_MODE_RGB565},
            .rotation_angle = PPA_SRM_ROTATION_ANGLE_0,
            .scale_x = 1.0f,
            .scale_y = 1.0f,
            .mode = PPA_TRANS_MODE_BLOCKING,
        };
        copied_by_ppa =
            ppa_do_scale_rotate_mirror(sync_ppa_client_, &config) == ESP_OK;
    }
    if (!copied_by_ppa) {
        constexpr size_t kStride = KORVO_DISPLAY_WIDTH * sizeof(uint16_t);
        const size_t offset = static_cast<size_t>(area.y1) * kStride +
                              static_cast<size_t>(area.x1) * sizeof(uint16_t);
        const auto* source = static_cast<const uint8_t*>(source_buffer) + offset;
        auto* destination = static_cast<uint8_t*>(destination_buffer) + offset;
        if (full_rows) {
            std::memcpy(destination, source, row_bytes * height);
        } else {
            for (uint32_t row = 0; row < height; ++row)
                std::memcpy(destination + row * kStride, source + row * kStride, row_bytes);
        }
        IncludeCacheRows(area.y1, area.y2);
    }
    if (copied_by_ppa) ++perf_sync_ppa_count_;
    else ++perf_sync_cpu_count_;
    const uint32_t duration_us =
        static_cast<uint32_t>(esp_timer_get_time() - started_us);
    perf_sync_total_us_ += duration_us;
    perf_sync_max_us_ = std::max(perf_sync_max_us_, duration_us);
}

void Esp32S31Korvo1Hardware::FlushDisplay(lv_display_t* display,
                                           const lv_area_t* area,
                                           uint8_t* pixels) {
    auto* hardware = static_cast<Esp32S31Korvo1Hardware*>(
        lv_display_get_user_data(display));
    /* While the presenter scans a full-screen Surface out directly, LVGL's
     * refresh timer is paused and must not touch the panel frame buffers. */
    if (korvo_pxa_surface::DirectScanoutActive()) {
        lv_display_flush_ready(display);
        return;
    }

    if (hardware != nullptr && hardware->render_started_us_ != 0 &&
        !hardware->draw_measured_) {
        hardware->draw_measured_ = true;
        hardware->RecordDrawTime(static_cast<uint32_t>(
            esp_timer_get_time() - hardware->render_started_us_));
    }

    if (hardware != nullptr && lv_display_flush_is_last(display)) {
        hardware->IncludeCacheRows(area->y1, area->y2);
        /* A Surface frame is composed once after LVGL finishes all dirty
         * regions. Surface-only updates deliberately invalidate one pixel,
         * avoiding an otherwise redundant full-screen LVGL redraw. */
        const auto composed = korvo_pxa_surface::ComposeFrame(pixels);
        if (composed.modified_pixels)
            hardware->IncludeCacheRows(0, KORVO_DISPLAY_HEIGHT - 1);
        pxa_board_performance_note_frame();
        const bool draw_overlay =
            pxa_board_performance_get(PXSYS_REFERENCE_PERFORMANCE_OVERLAY);
        if (draw_overlay) {
            hardware->IncludeCacheRows(kPerformanceOverlay.y1, kPerformanceOverlay.y2);
            hardware->rendered_damage_.Include(FrameDamage::Area{
                kPerformanceOverlay.x1, kPerformanceOverlay.y1,
                kPerformanceOverlay.x2, kPerformanceOverlay.y2});
            pxa_board_performance_draw_rgb565(
                reinterpret_cast<uint16_t*>(pixels), KORVO_DISPLAY_WIDTH,
                KORVO_DISPLAY_HEIGHT, KORVO_DISPLAY_WIDTH, 0, 0,
                KORVO_DISPLAY_WIDTH, KORVO_DISPLAY_HEIGHT, false);
        }
        const int64_t wait_started_us = esp_timer_get_time();
        const bool frame_ready = hardware->WaitForPendingFrame();
        const int64_t flush_started_us = esp_timer_get_time();
        const size_t index = hardware->FrameBufferIndex(pixels);
        bool submitted = false;
        if (frame_ready && index < hardware->stale_frames_.size()) {
            // The RGB driver recognizes the panel-owned buffer and queues
            // a flip. Its window selects the rows to write back to PSRAM.
            (void)xSemaphoreTake(hardware->frame_done_sem_, 0);
            submitted = esp_lcd_panel_draw_bitmap(
                hardware->panel_, 0, hardware->cache_first_row_,
                KORVO_DISPLAY_WIDTH, hardware->cache_last_row_ + 1, pixels) == ESP_OK;
        }
        if (!submitted) {
            ESP_LOGW(kTag, "%s", frame_ready ? "RGB frame buffer switch failed" :
                                             "Previous RGB frame did not complete");
            hardware->RetryFrame();
        } else {
#if PXA_KORVO_LVGL_DIAGNOSTICS
            hardware->perf_writeback_rows_ +=
                hardware->cache_last_row_ - hardware->cache_first_row_ + 1;
#endif
            hardware->CommitFrameDamage(index);
            hardware->performance_overlay_drawn_ = draw_overlay;
            hardware->frame_switch_pending_ = true;
            hardware->latest_frame_buffer_ = pixels;
            hardware->pending_composed_frame_id_ = composed.frame_id;
            hardware->pending_composed_input_timestamp_us_ =
                composed.input_timestamp_us;
            hardware->pending_composed_raster_ready_tick_us_ =
                composed.raster_ready_tick_us;
        }
        const int64_t flush_finished_us = esp_timer_get_time();
        hardware->RecordPresentTime(
            static_cast<uint32_t>(flush_finished_us - flush_started_us),
            static_cast<uint32_t>(flush_started_us - wait_started_us),
            frame_ready && submitted);
    }
    lv_display_flush_ready(display);
}

void Esp32S31Korvo1Hardware::OnDisplayEvent(lv_event_t* event) {
    auto* hardware = static_cast<Esp32S31Korvo1Hardware*>(
        lv_event_get_user_data(event));
    if (hardware == nullptr || korvo_pxa_surface::DirectScanoutActive()) return;
    if (lv_event_get_code(event) == LV_EVENT_REFR_START) {
        if (hardware->performance_overlay_drawn_ &&
            !pxa_board_performance_get(PXSYS_REFERENCE_PERFORMANCE_OVERLAY)) {
            if (lv_obj_t* screen = lv_display_get_screen_active(hardware->display_))
                lv_obj_invalidate_area(screen, &kPerformanceOverlay);
        }
        const lv_area_t* exposed = nullptr;
        if (const size_t count = korvo_pxa_surface::ExposedAreas(&exposed)) {
            // LVGL applies pending layouts right after this event. Do it now,
            // to know whether this refresh is going to compose a frame.
            lv_obj_update_layout(lv_display_get_screen_active(hardware->display_));
            lv_obj_update_layout(lv_display_get_layer_top(hardware->display_));
            lv_obj_update_layout(lv_display_get_layer_sys(hardware->display_));
            if (hardware->display_->inv_p != 0)
                for (size_t i = 0; i < count; ++i)
                    (void)lv_inv_area(hardware->display_, &exposed[i]);
        }
    } else if (lv_event_get_code(event) == LV_EVENT_RENDER_START) {
        hardware->PrepareFrame();
        hardware->render_started_us_ = esp_timer_get_time();
        hardware->draw_measured_ = false;
    } else if (lv_event_get_code(event) == LV_EVENT_RENDER_READY &&
               hardware->render_started_us_ != 0) {
        const int64_t finished_us = esp_timer_get_time();
        hardware->RecordRenderTime(static_cast<uint32_t>(
            finished_us - hardware->render_started_us_));
        hardware->render_started_us_ = 0;
        hardware->RecordFrame();
    } else if (lv_event_get_code(event) == LV_EVENT_REFR_READY) {
        // LVGL queues its previous-frame regions before REFR_READY. The
        // per-buffer damage tracking covers this synchronization instead.
        lv_ll_clear(&hardware->display_->sync_areas);
        if (hardware->retry_frame_) {
            hardware->retry_frame_ = false;
            const lv_area_t screen{0, 0, KORVO_DISPLAY_WIDTH - 1, KORVO_DISPLAY_HEIGHT - 1};
            (void)lv_inv_area(hardware->display_, &screen);
        }
    }
}

bool Esp32S31Korvo1Hardware::WaitForPendingFrame(uint32_t timeout_ms) {
    if (!frame_switch_pending_) return true;
    if (frame_done_sem_ == nullptr ||
        xSemaphoreTake(frame_done_sem_, pdMS_TO_TICKS(timeout_ms)) != pdTRUE)
        return false;
    const uint64_t observed_us = static_cast<uint64_t>(esp_timer_get_time());
    const uint32_t completed_low =
        frame_done_us_low_.load(std::memory_order_acquire);
    /* The wait is capped at 100 ms. Reconstruct the ISR timestamp across a
     * 32-bit microsecond wrap without a non-lock-free 64-bit ISR atomic. */
    const uint64_t completed_us =
        pxa_board_common::DisplayCompletionTimestamp(observed_us, completed_low);
    pxa_esp_surface_note_panel_presented(
        pending_composed_frame_id_, pending_composed_input_timestamp_us_,
        pending_composed_raster_ready_tick_us_, completed_us);
    pending_composed_frame_id_ = 0;
    pending_composed_input_timestamp_us_ = 0;
    frame_switch_pending_ = false;
    return true;
}

void Esp32S31Korvo1Hardware::AlignAfterDirectScanout(
    void* next_buffer, void* displayed_buffer) {
    if (display_ == nullptr || next_buffer == nullptr ||
        displayed_buffer == nullptr)
        return;

    lv_draw_buf_t* next = nullptr;
    for (auto& draw_buffer : draw_buffers_) {
        if (draw_buffer.data == next_buffer) {
            next = &draw_buffer;
            break;
        }
    }
    if (next == nullptr) {
        ESP_LOGE(kTag, "Cannot align LVGL after direct scanout");
        return;
    }
    // Select the buffer. Exchanging the pixels of two of the three buffers
    // would reverse their order, and a later frame could then be drawn into
    // the one the panel is still reading.
    display_->buf_act = next;
    latest_frame_buffer_ = displayed_buffer;
    frame_switch_pending_ = false;
    pending_composed_frame_id_ = 0;
    pending_composed_input_timestamp_us_ = 0;
    for (auto& stale : stale_frames_) stale.Fill();
    const size_t displayed_index = FrameBufferIndex(displayed_buffer);
    if (displayed_index < stale_frames_.size()) stale_frames_[displayed_index] = {};
    (void)xSemaphoreTake(frame_done_sem_, 0);
}

bool Esp32S31Korvo1Hardware::OnDirectScanoutTransition(
    bool entering, void* next_buffer, void* displayed_buffer, void* context) {
    auto* hardware = static_cast<Esp32S31Korvo1Hardware*>(context);
    if (hardware == nullptr) return false;
    if (entering) return hardware->WaitForPendingFrame();
    hardware->AlignAfterDirectScanout(next_buffer, displayed_buffer);
    return true;
}

bool Esp32S31Korvo1Hardware::OnFrameBufferComplete(
    esp_lcd_panel_handle_t, const esp_lcd_rgb_panel_event_data_t*,
    void* context) {
    auto* hardware = static_cast<Esp32S31Korvo1Hardware*>(context);
    if (hardware == nullptr || hardware->frame_done_sem_ == nullptr)
        return false;
    hardware->frame_done_us_low_.store(
        static_cast<uint32_t>(esp_timer_get_time()), std::memory_order_release);
    BaseType_t task_woken = pdFALSE;
    xSemaphoreGiveFromISR(hardware->frame_done_sem_, &task_woken);
    return task_woken == pdTRUE;
}

bool Esp32S31Korvo1Hardware::InitializeTouch() {
    const esp_lcd_panel_io_i2c_config_t io_config = {
        .dev_addr = ESP_LCD_TOUCH_IO_I2C_GT1151_ADDRESS,
        .scl_speed_hz = 400000,
        .control_phase_bytes = 1,
        .dc_bit_offset = 0,
        .lcd_cmd_bits = 16,
        .lcd_param_bits = 0,
        .flags = {.disable_control_phase = true},
        .transaction_timeout_ms = 20,
    };
    if (esp_lcd_new_panel_io_i2c(i2c_bus_, &io_config, &touch_io_) != ESP_OK) return false;
    const esp_lcd_touch_config_t touch_config = {
        .x_max = KORVO_DISPLAY_WIDTH,
        .y_max = KORVO_DISPLAY_HEIGHT,
        .rst_gpio_num = GPIO_NUM_NC,
        .int_gpio_num = GPIO_NUM_NC,
        .levels = {.reset = 0, .interrupt = 0},
        .flags = {.swap_xy = false, .mirror_x = false, .mirror_y = false},
    };
    if (esp_lcd_touch_new_i2c_gt1151(touch_io_, &touch_config, &touch_) != ESP_OK) return false;

    // esp_lvgl_port publishes only the first point from a multi-touch report.
    // Give every GT1151 contact a dedicated pointer indev instead, so the PXA
    // bridge emits one stable pointer_id per finger.
    if (!lvgl_port_lock(100)) return false;
    for (int i = 0; i < kTouchMaxPointers; ++i) {
        lv_indev_t* indev = lv_indev_create();
        if (indev == nullptr) continue;
        lv_indev_set_type(indev, LV_INDEV_TYPE_POINTER);
        lv_indev_set_read_cb(indev, TouchReadCallback);
        lv_indev_set_disp(indev, display_);
        lv_indev_set_driver_data(indev, this);
        lv_indev_set_user_data(
            indev, reinterpret_cast<void*>(static_cast<intptr_t>(i)));
        lv_timer_set_period(lv_indev_get_read_timer(indev), kTouchPollMs);
        touch_indevs_[i] = indev;
    }
    lvgl_port_unlock();
    if (touch_indevs_[0] == nullptr) return false;
    ESP_LOGI(kTag, "GT1151 ready: %d independent touch pointers",
             kTouchMaxPointers);
    return true;
}

void Esp32S31Korvo1Hardware::TouchReadCallback(lv_indev_t* indev,
                                                lv_indev_data_t* data) {
    auto* hardware = static_cast<Esp32S31Korvo1Hardware*>(
        lv_indev_get_driver_data(indev));
    if (hardware == nullptr) {
        data->state = LV_INDEV_STATE_RELEASED;
        return;
    }
    const int slot = static_cast<int>(
        reinterpret_cast<intptr_t>(lv_indev_get_user_data(indev)));
    if (slot < 0 || slot >= kTouchMaxPointers) {
        data->state = LV_INDEV_STATE_RELEASED;
        return;
    }
    data->timestamp = lv_tick_get();

    // All indevs share one controller report. The first callback in each
    // polling window refreshes that snapshot; the remaining callbacks merely
    // publish their own slot and never consume another report.
    const int64_t now_us = esp_timer_get_time();
    if (now_us - hardware->touch_last_poll_us_ >= kTouchPollMs * 1000) {
        // Drain the final UI flip even after the screen becomes static. This
        // existing LVGL poll never waits or consumes the guest presenter's IRQ.
        if (hardware->frame_switch_pending_ && !korvo_pxa_surface::DirectScanoutActive())
            (void)hardware->WaitForPendingFrame(0);
        hardware->PollTouchController();
    }
    portENTER_CRITICAL(&hardware->touch_lock_);
    bool cancelled = false;
    if (hardware->injected_touches_.active()) {
        bool more = false;
        const auto sample = hardware->injected_touches_.Read(slot, more);
        data->point = {sample.x, sample.y};
        data->state = sample.pressed ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
        data->continue_reading = more;
        cancelled = sample.cancel;
    } else {
        const auto& contact = hardware->touch_state_[slot];
        data->point = {contact.x, contact.y};
        data->state = contact.pressed ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
    }
    portEXIT_CRITICAL(&hardware->touch_lock_);
    // A reset silently drops the active object. wait_release emits PRESS_LOST
    // on the released sample, so the guest receives CANCEL without a click.
    if (cancelled) lv_indev_wait_release(indev);
#if PXA_KORVO_TOUCH_TRACE
    if (data->state != lv_indev_get_state(indev)) {
        ESP_LOGI(kTag, "physical touch slot=%d state=%s xy=%ld,%ld",
                 slot, data->state == LV_INDEV_STATE_PRESSED ? "down" : "up",
                 static_cast<long>(data->point.x), static_cast<long>(data->point.y));
    }
#endif
}

void Esp32S31Korvo1Hardware::PollTouchController() {
    const int64_t now_us = esp_timer_get_time();
    touch_last_poll_us_ = now_us;
    esp_lcd_touch_point_data_t points[kTouchMaxPointers] = {};
    uint8_t count = 0;
    uint8_t status = 0;
    const auto report = ReadKorvoTouchReport(status,
        [this](uint8_t& value) {
            return touch_io_ != nullptr &&
                esp_lcd_panel_io_rx_param(touch_io_, 0x814e, &value,
                                           sizeof(value)) == ESP_OK;
        },
        [this, &points, &count, &status] {
            return touch_ != nullptr && esp_lcd_touch_read_data(touch_) == ESP_OK &&
                esp_lcd_touch_get_data(touch_, points, &count,
                                       kTouchMaxPointers) == ESP_OK &&
                count == std::min<unsigned>(status & 0x0f, kTouchMaxPointers);
        });
    portENTER_CRITICAL(&touch_lock_);
    if (report == KorvoTouchReport::kReady) {
        touch_state_.Update(std::span<const esp_lcd_touch_point_data_t>(points, count),
                            now_us, KORVO_DISPLAY_WIDTH, KORVO_DISPLAY_HEIGHT);
    } else if (report == KorvoTouchReport::kNone) {
        touch_state_.NoReport(now_us);
    } else {
        touch_state_.ReadFailed(now_us);
    }
    portEXIT_CRITICAL(&touch_lock_);
    // Start the next poll window after I2C completes, so a slow transfer does
    // not make the next pointer consume a different controller snapshot.
    touch_last_poll_us_ = esp_timer_get_time();
#if PXA_KORVO_TOUCH_TRACE
    struct Trace {
        uint32_t polls = 0, ready = 0, idle = 0, errors = 0;
        uint32_t total_us = 0, max_us = 0;
        int64_t started_us = 0;
        uint8_t contacts = 0;
    };
    static Trace trace;
    const uint32_t duration_us = touch_last_poll_us_ - now_us;
    ++trace.polls;
    trace.ready += report == KorvoTouchReport::kReady;
    trace.idle += report == KorvoTouchReport::kNone;
    trace.errors += report == KorvoTouchReport::kError;
    trace.total_us += duration_us;
    trace.max_us = std::max(trace.max_us, duration_us);
    if (report == KorvoTouchReport::kReady && count != trace.contacts) {
        trace.contacts = count;
        ESP_LOGI(kTag, "touch report status=%02x contacts=%u", status, count);
    }
    if (touch_last_poll_us_ - trace.started_us >= 1000000) {
        ESP_LOGI(kTag, "touch polls=%lu ready=%lu idle=%lu errors=%lu read_us=%lu/%lu",
                 static_cast<unsigned long>(trace.polls),
                 static_cast<unsigned long>(trace.ready),
                 static_cast<unsigned long>(trace.idle),
                 static_cast<unsigned long>(trace.errors),
                 static_cast<unsigned long>(trace.total_us / trace.polls),
                 static_cast<unsigned long>(trace.max_us));
        const auto contacts = trace.contacts;
        trace = {};
        trace.started_us = touch_last_poll_us_;
        trace.contacts = contacts;
    }
#endif
}

bool Esp32S31Korvo1Hardware::InjectPointer(uint8_t id, uint16_t x, uint16_t y,
                                           bool pressed) {
    if (display_ == nullptr || id >= kTouchMaxPointers ||
        touch_indevs_[id] == nullptr || x >= KORVO_DISPLAY_WIDTH ||
        y >= KORVO_DISPLAY_HEIGHT) return false;
    portENTER_CRITICAL(&touch_lock_);
    if (!injected_touches_.active()) {
        // Do not take over a physical gesture already in progress.
        for (int i = 0; i < kTouchMaxPointers; ++i) {
            if (touch_state_[i].pressed) {
                portEXIT_CRITICAL(&touch_lock_);
                return false;
            }
        }
    }
    const bool accepted = injected_touches_.Push(id, x, y, pressed);
    portEXIT_CRITICAL(&touch_lock_);
    // The existing per-finger LVGL timers consume every queued edge on the
    // display owner task. PXADB never runs app callbacks or refreshes here.
    return accepted;
}

bool Esp32S31Korvo1Hardware::CancelInjectedPointer(uint8_t id) {
    portENTER_CRITICAL(&touch_lock_);
    const bool accepted = injected_touches_.Cancel(id);
    portEXIT_CRITICAL(&touch_lock_);
    return accepted;
}

bool Esp32S31Korvo1Hardware::RouteInjectedKey(pxadb::TestControlKey key) {
    switch (key) {
        case pxadb::TestControlKey::kBack:
            return QueueNavigation(KorvoNavigationAction::Back);
        case pxadb::TestControlKey::kHome:
            return QueueNavigation(KorvoNavigationAction::Home);
        case pxadb::TestControlKey::kVolumeUp:
            SetVolume(static_cast<uint8_t>(std::min<int>(100, volume() + 10)));
            return true;
        case pxadb::TestControlKey::kVolumeDown:
            SetVolume(static_cast<uint8_t>(volume() > 10 ? volume() - 10 : 0));
            return true;
    }
    return false;
}

bool Esp32S31Korvo1Hardware::CaptureDisplayedRgb565(uint16_t* pixels, size_t pixel_count) {
    pxadb::TestControlCaptureInfo info{};
    return CaptureRgb565(pixels, pixel_count, true, &info);
}

bool Esp32S31Korvo1Hardware::CaptureRgb565(
    uint16_t* pixels, size_t pixel_count, bool after_present,
    pxadb::TestControlCaptureInfo* info) {
    if (pixels == nullptr || info == nullptr || !lvgl_port_lock(1000)) return false;
    if (!korvo_pxa_surface::DirectScanoutActive()) {
        /* The presenter hands each composed frame straight to the LCD, so the
         * last presented buffer is the final screen image: Surface, water/UI
         * blending and trusted chrome included. */
        constexpr size_t kFramePixels =
            static_cast<size_t>(KORVO_DISPLAY_WIDTH) * KORVO_DISPLAY_HEIGHT;
        if (latest_frame_buffer_ == nullptr || pixel_count < kFramePixels ||
            (after_present && !WaitForPendingFrame())) {
            lvgl_port_unlock();
            return false;
        }
        std::memcpy(pixels, latest_frame_buffer_,
                    kFramePixels * sizeof(uint16_t));
        info->width = KORVO_DISPLAY_WIDTH;
        info->height = KORVO_DISPLAY_HEIGHT;
        info->stride_bytes = KORVO_DISPLAY_WIDTH * sizeof(uint16_t);
        info->frame_id = 0;
        info->completed_timestamp_us =
            static_cast<uint64_t>(esp_timer_get_time());
        info->source = "panel-framebuffer";
        lvgl_port_unlock();
        return true;
    }
    lvgl_port_unlock();
    korvo_pxa_surface::CompletedFrameInfo frame;
    if (!korvo_pxa_surface::SnapshotDisplayedFrame(
            pixels, pixel_count, after_present, 1000, &frame)) {
        return false;
    }
    info->width = frame.width;
    info->height = frame.height;
    info->stride_bytes = frame.stride_bytes;
    info->frame_id = frame.frame_id;
    info->completed_timestamp_us = frame.completed_timestamp_us;
    info->source = frame.source;
    return true;
}

bool Esp32S31Korvo1Hardware::ConfigurePxadbControls() {
    pxadb::TestControlAdapter adapter;
    adapter.context = this;
    adapter.width = KORVO_DISPLAY_WIDTH;
    adapter.height = KORVO_DISPLAY_HEIGHT;
    adapter.max_pointers = kTouchMaxPointers;
    /* The panel is always on, so injected presses need no wake-up step. The
     * component injects the pointer only when this hook reports "deliver":
     * returning false swallows the whole gesture. */
    adapter.route_pointer_down = [](void*) { return true; };
    adapter.inject_pointer = [](void* context, uint8_t id, uint16_t x, uint16_t y,
                                bool pressed) {
        return static_cast<Esp32S31Korvo1Hardware*>(context)
            ->InjectPointer(id, x, y, pressed);
    };
    adapter.cancel_pointer = [](void* context, uint8_t id) {
        return static_cast<Esp32S31Korvo1Hardware*>(context)
            ->CancelInjectedPointer(id);
    };
    adapter.route_key = [](void* context, pxadb::TestControlKey key) {
        return static_cast<Esp32S31Korvo1Hardware*>(context)
            ->RouteInjectedKey(key);
    };
    adapter.capture_rgb565 = [](
        void* context, uint16_t* pixels, size_t pixel_count,
        bool after_present, pxadb::TestControlCaptureInfo* info) {
        return static_cast<Esp32S31Korvo1Hardware*>(context)->CaptureRgb565(
            pixels, pixel_count, after_present, info);
    };
    adapter.presentation_fps_x10 = [](void*) { return pxa_board_performance_refresh(); };
    const esp_err_t result = pxadb::ConfigureTestControl(&adapter);
    return result == ESP_OK || result == ESP_ERR_NOT_SUPPORTED;
}

void Esp32S31Korvo1Hardware::ScheduleStatusUpdate() {
    if (system_ == nullptr || status_update_pending_.exchange(true)) return;
    lv_lock();
    lv_async_call(StatusOnLvgl, this);
    lv_unlock();
}

void Esp32S31Korvo1Hardware::PublishStatus() {
    if (system_ == nullptr) return;

    pxsys_system_status_snapshot_t status;
    pxsys_system_status_snapshot_init(&status);
    (void)pxa_board_update_status(&status);

    const bool wifi_ready = wifi_initialized_.load();
    const bool wifi_enabled = wifi_ready && wifi_enabled_.load();
    bool connected = false;
    int rssi = -100;
    if (wifi_enabled) {
        auto& wifi = pxa_wifi::Manager::GetInstance();
        connected = wifi.IsConnected();
        if (connected) rssi = wifi.GetRssi();
    }
    status.network_connected = connected;
    status.network_type = connected ? PXSYS_NETWORK_WIFI : PXSYS_NETWORK_NONE;
    status.network_signal_level = connected ? SignalLevel(rssi) : 0;
    status.wifi_supported = wifi_ready;
    status.wifi_enabled = wifi_enabled;
    status.wifi_connected = connected;
    status.wifi_signal_level = status.network_signal_level;
    status.volume_supported = audio_initialized_.load();
    status.volume_percent = volume();
    (void)pxsys_system_status_service_update(
        pxsys_standard_system_status(system_), &status);
}

void Esp32S31Korvo1Hardware::StatusTimer(void* context) {
    static_cast<Esp32S31Korvo1Hardware*>(context)->ScheduleStatusUpdate();
}

void Esp32S31Korvo1Hardware::StatusOnLvgl(void* context) {
    auto* self = static_cast<Esp32S31Korvo1Hardware*>(context);
    self->status_update_pending_.store(false);
    self->PublishStatus();
}

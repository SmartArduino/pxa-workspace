#include "pai_touch_hardware.h"

#include "pai_touch_config.h"
#include "pai_touch_camera.h"
#include "pai_touch_display_dma.h"
#include <src/draw/lv_draw_buf_private.h>
#include <src/misc/cache/instance/lv_image_cache.h>
#include <src/misc/cache/instance/lv_image_header_cache.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>
#include <utility>

#include <adc_battery_monitor.h>
#include <button.h>
#include <driver/i2c_master.h>
#include <driver/ledc.h>
#include <driver/spi_common.h>
#include <esp_err.h>
#include <esp_app_desc.h>
#include <esp_lcd_panel_io.h>
#include <esp_lcd_panel_ops.h>
#include <esp_lcd_panel_vendor.h>
#include <esp_lcd_touch.h>
#include <esp_lcd_touch_cst826.h>
#include <esp_log.h>
#include <esp_heap_caps.h>
#include <esp_lvgl_port.h>
#include <esp_netif_sntp.h>
#include <pxa_system_clock.h>
#include <esp_system.h>
#include <nvs.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <pxa/pxa_esp_surface.h>
#include <pxa/pxa_host.h>
#include <pxa/pxa_host_interaction.h>
#include <pxa/pxa_board_port.h>
#include <pxsys/reference_lvgl.h>
#include <pxsys/standard_system.h>
#include <pxsys/task_manager.h>
#include <pxa_wifi/manager.h>

#include "parallel_sw_rotation_flush.h"
#include "te_sync_panel.h"
#include "display/logical_pointer_coordinates.h"

namespace {
constexpr char kTag[] = "PaiTouchHw";
constexpr uint32_t kLcdClockHz = 80 * 1000 * 1000;
static_assert(kPaiLcdTransferBytes ==
              PAI_DISPLAY_HEIGHT * PXA_PAI_LCD_TRANSFER_LINES * sizeof(uint16_t));
static_assert(PAI_DISPLAY_WIDTH % PXA_PAI_LCD_TRANSFER_LINES == 0);
constexpr int kLcdQueueDepth = 2;
constexpr uint32_t kTouchPollMs = 5;
constexpr uint32_t kDisplayRefreshMs = 12;
// Release every contact when the controller stops answering, otherwise a
// failed I2C read would leave a pointer latched down.
constexpr int64_t kTouchReleaseTimeoutUs = 150 * 1000;
constexpr int64_t kPowerButtonMinPressUs = 50 * 1000;
constexpr int64_t kPowerButtonTouchGuardUs = 350 * 1000;
constexpr char kPerformanceNamespace[] = "pxa_perf";
constexpr char kPerformanceOverlayKey[] = "overlay";
constexpr char kPerformanceLogKey[] = "log";

void* AllocateImagePixels(size_t bytes, lv_color_format_t) {
    // Match LVGL's default alignment padding. No internal-RAM fallback: an
    // exhausted image cache must not take RAM needed by audio or Flash I/O.
    if (bytes > SIZE_MAX - (LV_DRAW_BUF_ALIGN - 1)) return nullptr;
    return heap_caps_malloc(bytes + LV_DRAW_BUF_ALIGN - 1,
                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
}

void FreeImagePixels(void* pixels) { heap_caps_free(pixels); }

struct LcdCommand {
    uint8_t command;
    uint8_t data[32];
    uint8_t length;
    uint16_t delay_ms;
};

// BOE WV020JAU-N80 / JD9853 supplier sequence dated 2024-05-17.
constexpr LcdCommand kLcdCommands[] = {
    {0x01, {}, 0, 10},
    {0xDF, {0x98, 0x53}, 2, 0},
    {0xDE, {0x00}, 1, 0},
    {0xB2, {0x25}, 1, 0},
    {0xB7, {0x00, 0x29, 0x00, 0x51}, 4, 0},
    {0xBB, {0x47, 0x1F, 0x46, 0x71, 0x73, 0xF0}, 6, 0},
    {0xBC, {0x77}, 1, 0},
    {0xC0, {0x44, 0xA4}, 2, 0},
    {0xC1, {0x12}, 1, 0},
    {0xC3, {0x7D, 0x07, 0x14, 0x06, 0xC8, 0x71, 0x6C, 0x77}, 8, 0},
    {0xC4, {0x08, 0x00, 0x94, 0xA9, 0x25, 0x0A, 0x16, 0x79,
            0x25, 0x0A, 0x16, 0x82}, 12, 0},
    {0xC8, {0x3F, 0x33, 0x2B, 0x25, 0x29, 0x28, 0x22, 0x21,
            0x20, 0x1F, 0x1E, 0x14, 0x0F, 0x0A, 0x06, 0x00,
            0x3F, 0x33, 0x2B, 0x25, 0x29, 0x28, 0x22, 0x21,
            0x20, 0x1F, 0x1E, 0x14, 0x0F, 0x0A, 0x06, 0x00}, 32, 0},
    {0xD0, {0x04, 0x06, 0x6B, 0x0F, 0x00}, 5, 0},
    {0xD7, {0x00, 0x30}, 2, 0},
    {0xE6, {0x10}, 1, 0},
    {0xDE, {0x01}, 1, 0},
    {0xB7, {0x03, 0x13, 0xEF, 0x35, 0x35}, 5, 0},
    {0xC1, {0x14, 0x15, 0xC0}, 3, 0},
    {0xC2, {0x06, 0x3A}, 2, 0},
    {0xC4, {0x72, 0x12}, 2, 0},
    {0xC5, {0x03}, 1, 0},
    {0xBB, {0x04}, 1, 0},
    {0xD7, {0x12}, 1, 0},
    {0xBE, {0x00}, 1, 0},
    {0xDE, {0x02}, 1, 0},
    {0xBD, {0x03, 0x53}, 2, 0},
    {0xDE, {0x00}, 1, 0},
    {0x35, {0x00}, 1, 0},
    {0x36, {0x00}, 1, 0},
    {0x3A, {0x05}, 1, 0},
    {0x2A, {0x00, 0x00, 0x00, 0xEF}, 4, 0},
    {0x2B, {0x00, 0x00, 0x01, 0x27}, 4, 0},
    {0x11, {}, 0, 120},
    {0xDE, {0x03}, 1, 0},
    {0xB5, {0x23}, 1, 0},
    {0xDE, {0x00}, 1, 0},
    {0x29, {}, 0, 1},
};

uint8_t SignalLevel(int rssi) {
    if (rssi >= -55) return 4;
    if (rssi >= -67) return 3;
    if (rssi >= -75) return 2;
    if (rssi >= -85) return 1;
    return 0;
}
}  // namespace

bool PaiTouchHardware::PerformanceGet(
    pxsys_reference_performance_option_t option) const {
    switch (option) {
        case PXSYS_REFERENCE_PERFORMANCE_OVERLAY:
            return zuowei_pai_touch::ParallelSoftwareRotationFlush::
                PerformanceOverlayEnabled();
        case PXSYS_REFERENCE_PERFORMANCE_LOG:
            return zuowei_pai_touch::ParallelSoftwareRotationFlush::
                PerformanceLogEnabled();
        default:
            return false;
    }
}

bool PaiTouchHardware::PerformanceSet(
    pxsys_reference_performance_option_t option, bool enabled) {
    const char* key = nullptr;
    switch (option) {
        case PXSYS_REFERENCE_PERFORMANCE_OVERLAY:
            key = kPerformanceOverlayKey;
            break;
        case PXSYS_REFERENCE_PERFORMANCE_LOG:
            key = kPerformanceLogKey;
            break;
        default:
            return false;
    }
    nvs_handle_t handle;
    if (nvs_open(kPerformanceNamespace, NVS_READWRITE, &handle) != ESP_OK)
        return false;
    const esp_err_t result = nvs_set_u8(handle, key, enabled ? 1 : 0);
    const esp_err_t committed = result == ESP_OK ? nvs_commit(handle) : result;
    nvs_close(handle);
    if (committed != ESP_OK) return false;
    if (option == PXSYS_REFERENCE_PERFORMANCE_OVERLAY)
        zuowei_pai_touch::ParallelSoftwareRotationFlush::
            SetPerformanceOverlayEnabled(enabled);
    else
        zuowei_pai_touch::ParallelSoftwareRotationFlush::
            SetPerformanceLogEnabled(enabled);
    return true;
}

bool PaiTouchHardware::Initialize() {
    // Wake the JL701 before display and network startup can leave it idle.
    if (!audio_.Initialize()) ESP_LOGW(kTag, "Continuing without JL701 audio");
    if (!InitializeDisplay()) return false;
    if (!lvgl_port_lock(1000)) return false;
    lv_lock();
    boot_screen_.Show(display_);
    lv_unlock();
    lvgl_port_unlock();
    ShowInitialFrame();
    nvs_handle_t performance_handle;
    if (nvs_open(kPerformanceNamespace, NVS_READONLY, &performance_handle) ==
        ESP_OK) {
        uint8_t enabled = 0;
        if (nvs_get_u8(performance_handle, kPerformanceOverlayKey, &enabled) ==
            ESP_OK) {
            zuowei_pai_touch::ParallelSoftwareRotationFlush::
                SetPerformanceOverlayEnabled(enabled != 0);
        }
        if (nvs_get_u8(performance_handle, kPerformanceLogKey, &enabled) ==
            ESP_OK) {
            zuowei_pai_touch::ParallelSoftwareRotationFlush::
                SetPerformanceLogEnabled(enabled != 0);
        }
        nvs_close(performance_handle);
    }
    touch_ready_ = InitializeTouch();
    if (!touch_ready_) ESP_LOGW(kTag, "Continuing without touch input");
    if (!PaiTouchInitializeCamera()) ESP_LOGW(kTag, "Camera port unavailable");
    if (!InitializeAdc()) return false;
    InitializeButtons();
    if (!InitializeWifi()) ESP_LOGW(kTag, "Continuing without Wi-Fi");

    const esp_timer_create_args_t timer_config = {
        .callback = StatusTimer,
        .arg = this,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "pxsys_status",
        .skip_unhandled_events = true,
    };
    ESP_ERROR_CHECK(esp_timer_create(&timer_config, &status_timer_));
    ESP_ERROR_CHECK(esp_timer_start_periodic(status_timer_, 1000 * 1000));
    if (touch_ready_ && !RegisterInteraction())
        ESP_LOGW(kTag, "Physical touch interaction description unavailable");
    return true;
}

bool PaiTouchHardware::InitializeDisplay() {
    const ledc_timer_config_t backlight_timer = {
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .duty_resolution = LEDC_TIMER_10_BIT,
        .timer_num = LEDC_TIMER_0,
        .freq_hz = 25000,
        .clk_cfg = LEDC_AUTO_CLK,
        .deconfigure = false,
    };
    const ledc_channel_config_t backlight_channel = {
        .gpio_num = PAI_LCD_BACKLIGHT,
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel = LEDC_CHANNEL_0,
        .intr_type = LEDC_INTR_DISABLE,
        .timer_sel = LEDC_TIMER_0,
        .duty = 0,
        .hpoint = 0,
        .flags = {.output_invert = false},
    };
    ESP_ERROR_CHECK(ledc_timer_config(&backlight_timer));
    ESP_ERROR_CHECK(ledc_channel_config(&backlight_channel));

    spi_bus_config_t bus = {};
    bus.mosi_io_num = PAI_LCD_MOSI;
    bus.miso_io_num = GPIO_NUM_NC;
    bus.sclk_io_num = PAI_LCD_CLOCK;
    bus.quadwp_io_num = GPIO_NUM_NC;
    bus.quadhd_io_num = GPIO_NUM_NC;
    bus.max_transfer_sz = kPaiLcdTransferBytes;
    ESP_ERROR_CHECK(spi_bus_initialize(SPI2_HOST, &bus, SPI_DMA_CH_AUTO));

    esp_lcd_panel_io_spi_config_t io = {};
    io.cs_gpio_num = PAI_LCD_CS;
    io.dc_gpio_num = PAI_LCD_DC;
    io.spi_mode = 3;
    io.pclk_hz = kLcdClockHz;
    io.trans_queue_depth = kLcdQueueDepth;
    io.lcd_cmd_bits = 8;
    io.lcd_param_bits = 8;
    /* Rotation buffers live in aligned PSRAM. ESP32-S3 DMA can consume them
     * directly, avoiding an SRAM copy for each DMA transaction in normal operation. */
    io.flags.psram_dma_direct = true;
    PaiTouchDisplayDmaBeginBinding(SPI2_HOST);
    const auto io_result = esp_lcd_new_panel_io_spi(SPI2_HOST, &io, &panel_io_);
    PaiTouchDisplayDmaEndBinding();
    ESP_ERROR_CHECK(io_result);

    esp_lcd_panel_dev_config_t panel_config = {};
    panel_config.reset_gpio_num = PAI_LCD_RESET;
    panel_config.rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB;
    panel_config.bits_per_pixel = 16;
    ESP_ERROR_CHECK(esp_lcd_new_panel_st7789(panel_io_, &panel_config, &panel_));
    ESP_ERROR_CHECK(esp_lcd_panel_reset(panel_));
    vTaskDelay(pdMS_TO_TICKS(120));
    for (const auto& command : kLcdCommands) {
        ESP_ERROR_CHECK(esp_lcd_panel_io_tx_param(
            panel_io_, command.command,
            command.length == 0 ? nullptr : command.data, command.length));
        if (command.delay_ms != 0) vTaskDelay(pdMS_TO_TICKS(command.delay_ms));
    }
    ESP_ERROR_CHECK(esp_lcd_panel_invert_color(panel_, false));
    ESP_ERROR_CHECK(esp_lcd_panel_swap_xy(panel_, false));
    ESP_ERROR_CHECK(esp_lcd_panel_mirror(panel_, false, false));
    ESP_ERROR_CHECK(esp_lcd_panel_disp_on_off(panel_, true));

    esp_lcd_panel_handle_t synchronized_panel = nullptr;
    ESP_ERROR_CHECK(CreateTeSynchronizedPanel(
        panel_io_, panel_, PAI_LCD_TE, PAI_DISPLAY_HEIGHT, PAI_DISPLAY_WIDTH,
        1, &synchronized_panel));
    panel_ = synchronized_panel;

    lv_init();
    const lvgl_port_cfg_t port = {
        .task_priority = 4,
        .task_stack = 10 * 1024,
        .task_affinity = 1,
        .task_max_sleep_ms = 100,
        .task_stack_caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_DEFAULT,
        .timer_period_ms = 2,
    };
    ESP_ERROR_CHECK(lvgl_port_init(&port));

    // sdkconfig.defaults does not override a saved board sdkconfig. Enforce
    // the board's image budget at runtime too, including existing builds.
    // CLIB malloc on this board prefers PSRAM; decoded images are not DMA
    // buffers and must not consume the remaining internal RAM.
    if (!lvgl_port_lock(1000)) return false;
    lv_lock();
#if LVGL_VERSION_MAJOR == 9 && LVGL_VERSION_MINOR >= 6
    auto* image_handlers = lv_draw_buf_get_image_handlers();
#else
    auto* image_handlers = lv_draw_buf_get_image_cache_handlers();
#endif
    image_handlers->buf_malloc_cb = AllocateImagePixels;
    image_handlers->buf_free_cb = FreeImagePixels;
    lv_image_cache_resize(1024 * 1024, true);
    lv_image_header_cache_resize(32, true);
    lv_unlock();
    lvgl_port_unlock();

    const lvgl_port_display_cfg_t display_config = {
        .io_handle = panel_io_,
        .panel_handle = panel_,
        .control_handle = nullptr,
        .buffer_size = PAI_DISPLAY_WIDTH * PAI_DISPLAY_HEIGHT,
        .double_buffer = false,
        .trans_size = 0,
        .hres = PAI_DISPLAY_HEIGHT,
        .vres = PAI_DISPLAY_WIDTH,
        .monochrome = false,
        .rotation = {.swap_xy = false, .mirror_x = false, .mirror_y = false},
        .color_format = LV_COLOR_FORMAT_RGB565,
        .flags = {
            .buff_dma = false,
            .buff_spiram = true,
            .sw_rotate = true,
            .swap_bytes = true,
            .full_refresh = false,
            .direct_mode = true,
        },
    };
    if (!lvgl_port_lock(1000)) return false;
    lv_lock();
    display_ = lvgl_port_add_disp(&display_config);
    if (display_ != nullptr) {
        lv_display_set_rotation(display_, LV_DISPLAY_ROTATION_270);
        parallel_rotation_ = zuowei_pai_touch::ParallelSoftwareRotationFlush::Install(
                display_, panel_io_, panel_);
        if (!parallel_rotation_) {
            ESP_LOGW(kTag, "Parallel display rotation unavailable");
            lv_display_set_render_mode(display_, LV_DISPLAY_RENDER_MODE_FULL);
        } else {
            // Board code owns mounting and App rotations, including input.
            lv_display_set_rotation(display_, LV_DISPLAY_ROTATION_0);
            lv_display_set_resolution(display_, PAI_DISPLAY_WIDTH, PAI_DISPLAY_HEIGHT);
            // Let the display worker pick up fresh damage between TE pulses.
            // A valid saved sdkconfig may still have the old 32 ms default.
            lv_timer_set_period(lv_display_get_refr_timer(display_), kDisplayRefreshMs);
        }
    }
    lv_unlock();
    lvgl_port_unlock();
    ESP_LOGI(kTag, "JD9853 display initialized as 296x240");
    return display_ != nullptr;
}

void PaiTouchHardware::DisplaySize(uint16_t* width, uint16_t* height) const {
    const uint8_t r = display_rotation_.load();
    *width = pxa_display_logical_width(PAI_DISPLAY_WIDTH, PAI_DISPLAY_HEIGHT, r);
    *height = pxa_display_logical_height(PAI_DISPLAY_WIDTH, PAI_DISPLAY_HEIGHT, r);
}

bool PaiTouchHardware::SetDisplayRotation(uint8_t rotation) {
    if (rotation > 3 || !parallel_rotation_) return false;
    if (rotation == display_rotation_.load()) return true;
    if (!zuowei_pai_touch::ParallelSoftwareRotationFlush::SetRotation(rotation)) return false;
    portENTER_CRITICAL(&touch_lock_);
    bool physical = false;
    for (int i = 0; i < kTouchMaxPointers; ++i) {
        physical |= !injected_mode_ && touch_slot_pressed_[i];
        // Preserve the last physical report until the controller reports a
        // release. Clearing it here would unblock a held finger on a read
        // callback that runs before the next I2C poll.
        if (injected_mode_) touch_slot_pressed_[i] = false;
        touch_logged_pressed_[i] = false;
    }
    injected_mode_ = false;
    injected_pending_samples_ = injected_cancels_ = 0;
    rotation_touch_blocked_ = physical;
    display_rotation_.store(rotation);
    const auto cancel = input_takeover_;
    void* cancel_context = input_takeover_context_;
    portEXIT_CRITICAL(&touch_lock_);
    for (auto* input : physical_pointers_) if (input) {
        lv_indev_reset(input, nullptr);
        if (physical) lv_indev_wait_release(input);
    }
    if (cancel) cancel(cancel_context);
    return true;
}

// Published once before Host/PXADB; no injected-input capability is inferred.
bool PaiTouchHardware::RegisterInteraction() {
    if (!touch_ready_) return false;
    unsigned contacts = 0;
    // Physical contact0 must have a route; a hole cannot count as a contact.
    for (auto* pointer : physical_pointers_) {
        if (!pointer) break;
        ++contacts;
    }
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
    static const pxa_host_interaction_t descriptor = {
        .struct_size = sizeof(pxa_host_interaction_t),
        .vendor = "unknown", .model = "pai-touch", .hardware_revision = "unknown",
        .firmware_id = app->project_name, .firmware_version = app->version,
        .build_id = build_id.data(), .profile_id = "pxa.reference.pai-touch.touch", .revision = 1,
        .width = PAI_DISPLAY_WIDTH, .height = PAI_DISPLAY_HEIGHT, .shape = "rounded",
        .touch = 1, .simultaneous = -1, .max_contacts = static_cast<int8_t>(contacts),
        .controls = controls, .control_count = 1, .modes = modes, .mode_count = 1,
    };
    return pxa_host_interaction_register_with_viewport(&descriptor,
        [](void* context, uint16_t* width, uint16_t* height) {
            static_cast<PaiTouchHardware*>(context)->DisplaySize(width, height);
            return *width && *height;
        }, this);
}

bool PaiTouchHardware::InitializeTouch() {
    i2c_master_bus_handle_t bus = nullptr;
    esp_lcd_panel_io_handle_t touch_io = nullptr;
    const i2c_master_bus_config_t bus_config = {
        .i2c_port = PAI_TOUCH_I2C_PORT,
        .sda_io_num = PAI_TOUCH_SDA,
        .scl_io_num = PAI_TOUCH_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .flags = {.enable_internal_pullup = true},
    };
    esp_err_t result = i2c_new_master_bus(&bus_config, &bus);
    if (result != ESP_OK) return false;

    esp_lcd_panel_io_i2c_config_t io = ESP_LCD_TOUCH_IO_I2C_CST826_CONFIG();
    io.scl_speed_hz = 400 * 1000;
    result = esp_lcd_new_panel_io_i2c(bus, &io, &touch_io);
    if (result != ESP_OK) return false;
    const esp_lcd_touch_config_t touch_config = {
        .x_max = PAI_DISPLAY_HEIGHT,
        .y_max = PAI_DISPLAY_WIDTH,
        .rst_gpio_num = PAI_TOUCH_RESET,
        .int_gpio_num = PAI_TOUCH_INTERRUPT,
        .levels = {.reset = 0, .interrupt = 0},
        .flags = {.swap_xy = false, .mirror_x = false, .mirror_y = false},
    };
    result = esp_lcd_touch_new_i2c_cst826(touch_io, &touch_config, &touch_);
    if (result != ESP_OK) return false;
    if (PAI_TOUCH_INTERRUPT != GPIO_NUM_NC &&
        esp_lcd_touch_register_interrupt_callback_with_data(
            touch_, TouchInterrupt, this) != ESP_OK) {
        ESP_LOGW(kTag, "Touch interrupt unavailable, polling only");
    }

    // esp_lvgl_port publishes only the first point from a multi-touch report.
    // Give every CST826 contact a dedicated pointer indev instead, so the PXA
    // bridge emits one stable pointer_id per finger.
    if (!lvgl_port_lock(100)) return false;
    lv_lock();
    for (int i = 0; i < kTouchMaxPointers; ++i) {
        lv_indev_t* indev = lv_indev_create();
        if (indev == nullptr) continue;
        lv_indev_set_type(indev, LV_INDEV_TYPE_POINTER);
        lv_indev_set_read_cb(indev, ReadPhysicalPointer);
        lv_indev_set_disp(indev, display_);
        lv_indev_set_driver_data(indev, this);
        lv_indev_set_user_data(
            indev, reinterpret_cast<void*>(static_cast<intptr_t>(i)));
        lv_timer_set_period(lv_indev_get_read_timer(indev), kTouchPollMs);
        physical_pointers_[i] = indev;
    }
    lv_unlock();
    lvgl_port_unlock();
    if (physical_pointers_[0] == nullptr) return false;
    ESP_LOGI(kTag, "CST826 ready: %d independent touch pointers",
             kTouchMaxPointers);
    return true;
}

bool PaiTouchHardware::InitializeAdc() {
    const adc_oneshot_unit_init_cfg_t adc_config = {
        .unit_id = PAI_BUTTON_ADC_UNIT,
    };
    if (adc_oneshot_new_unit(&adc_config, &adc_) != ESP_OK) return false;
    battery_ = new AdcBatteryMonitor(
        ADC_UNIT_1, PAI_BATTERY_ADC_CHANNEL, 5100.0f, 10000.0f,
        PAI_BATTERY_CHARGING, adc_);
    return battery_ != nullptr;
}

void PaiTouchHardware::InitializeButtons() {
    button_adc_config_t config = {};
    config.adc_channel = PAI_BUTTON_ADC_CHANNEL;
    config.adc_handle = &adc_;

    config.button_index = 0;
    config.min = PAI_BUTTON_POWER_MIN;
    config.max = PAI_BUTTON_POWER_MAX;
    power_button_ = new AdcButton(config, 1500);
    config.button_index = 1;
    config.min = PAI_BUTTON_HOME_MIN;
    config.max = PAI_BUTTON_HOME_MAX;
    home_button_ = new AdcButton(config, 1500);
    config.button_index = 2;
    config.min = PAI_BUTTON_UP_MIN;
    config.max = PAI_BUTTON_UP_MAX;
    volume_up_button_ = new AdcButton(config);
    config.button_index = 3;
    config.min = PAI_BUTTON_DOWN_MIN;
    config.max = PAI_BUTTON_DOWN_MAX;
    volume_down_button_ = new AdcButton(config);

    power_button_->OnPressDown([this]() { HandlePowerButtonPressDown(); });
    power_button_->OnPressUp([this]() { HandlePowerButtonPressUp(); });
    power_button_->OnLongPress([this]() { HandlePowerButtonLongPress(); });
    home_button_->OnPressDown([this]() {
        home_button_woke_screen_ = WakeScreenOnKeyPress();
    });
    home_button_->OnClick([this]() {
        if (std::exchange(home_button_woke_screen_, false)) return;
        NavigateBack();
    });
    home_button_->OnLongPress([this]() {
        if (home_button_woke_screen_) return;
        EnterWifiProvisioning();
    });
    volume_up_button_->OnPressDown([this]() {
        volume_up_woke_screen_ = WakeScreenOnKeyPress();
        if (volume_up_woke_screen_) return;
        if (!pxa_host_captures_volume_keys() ||
            !pxa_host_post_key(PXA_HOST_KEY_VOLUME_UP)) {
            SetVolume(std::min<int>(100, volume() + 10));
        }
    });
    volume_up_button_->OnPressUp([this]() {
        if (std::exchange(volume_up_woke_screen_, false)) return;
        if (pxa_host_captures_volume_keys())
            (void)pxa_host_post_key(PXA_HOST_KEY_VOLUME_UP_RELEASED);
    });
    volume_down_button_->OnPressDown([this]() {
        volume_down_woke_screen_ = WakeScreenOnKeyPress();
        if (volume_down_woke_screen_) return;
        if (!pxa_host_captures_volume_keys() ||
            !pxa_host_post_key(PXA_HOST_KEY_VOLUME_DOWN)) {
            SetVolume(volume() > 10 ? volume() - 10 : 0);
        }
    });
    volume_down_button_->OnPressUp([this]() {
        if (std::exchange(volume_down_woke_screen_, false)) return;
        if (pxa_host_captures_volume_keys())
            (void)pxa_host_post_key(PXA_HOST_KEY_VOLUME_DOWN_RELEASED);
    });
}

bool PaiTouchHardware::InitializeWifi() {
    pxa_wifi::Config config;
    config.ssid_prefix = "PaiTouch";
    auto& wifi = pxa_wifi::Manager::GetInstance();
    wifi.SetEventCallback([this](pxa_wifi::Event event) {
        if (event == pxa_wifi::Event::Connected && time_sync_initialized_.load()) {
            const esp_err_t result = esp_netif_sntp_start();
            if (result != ESP_OK)
                ESP_LOGW(kTag, "Unable to start time sync: %s",
                         esp_err_to_name(result));
        }
        if (event == pxa_wifi::Event::Connected || event == pxa_wifi::Event::Disconnected ||
            event == pxa_wifi::Event::ConfigModeEnter ||
            event == pxa_wifi::Event::ConfigModeExit) {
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

void PaiTouchHardware::AttachSystem(pxsys_standard_system_t* system,
                                    pxsys_reference_lvgl_t* reference_ui) {
    boot_screen_.Hide();
    system_ = system;
    reference_ui_ = reference_ui;
    if (reference_ui_ != nullptr) {
        (void)pxsys_reference_lvgl_set_lock_changed_callback(
            reference_ui_, this,
            [](void* context, bool locked) {
                static_cast<PaiTouchHardware*>(context)->OnLockChanged(locked);
            });
        (void)pxsys_reference_lvgl_set_power_action_callback(
            reference_ui_, this,
            [](void* context, pxsys_reference_power_action_t action) {
                auto* self = static_cast<PaiTouchHardware*>(context);
                if (action == PXSYS_REFERENCE_POWER_ACTION_SHUTDOWN) {
                    (void)self->RequestPowerOff();
                    return;
                }
                if (xTaskCreate(
                        [](void*) {
                            (void)pxa_host_prepare_shutdown(1200);
                            vTaskDelay(pdMS_TO_TICKS(120));
                            esp_restart();
                        },
                        "system_restart", 2048, nullptr, 4, nullptr) !=
                    pdPASS) {
                    ESP_LOGE(kTag, "Cannot create restart task");
                }
            });
        (void)pxsys_reference_lvgl_set_power_menu_changed_callback(
            reference_ui_, nullptr,
            [](void*, bool visible) {
                pxa_esp_surface_set_power_overlay_visible(visible);
            });
        OnLockChanged(pxsys_reference_lvgl_is_locked(reference_ui_));
    }
    PublishStatus();
}

void PaiTouchHardware::SetWifiEnabled(bool enabled) {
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

void PaiTouchHardware::SetBrightness(uint8_t percent) {
    percent = std::min<uint8_t>(percent, 100);
    brightness_.store(percent);
    ApplyBacklight();
    ScheduleStatusUpdate();
}

void PaiTouchHardware::ApplyBacklight() {
    const uint8_t effective = std::min(brightness_.load(),
                                       idle_dim_percent_.load());
    ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0,
                  screen_enabled_.load()
                      ? static_cast<uint32_t>(effective) * 1023 / 100
                      : 0);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0);
}

void PaiTouchHardware::SetIdleDim(bool enabled, uint8_t percent) {
    idle_dim_percent_.store(enabled ? std::min<uint8_t>(percent, 100) : 100);
    ApplyBacklight();
}

void PaiTouchHardware::AutoScreenOff() {
    if (!screen_enabled_.exchange(false)) return;
    pxa_esp_surface_set_display_unlocked(false);
    (void)pxa_host_set_display_interactive(false);
    ApplyBacklight();
}

void PaiTouchHardware::SetVolume(uint8_t percent) {
    audio_.SetVolume(percent);
    ScheduleStatusUpdate();
}

void PaiTouchHardware::PublishStatus() {
    if (system_ == nullptr) return;
    pxsys_system_status_snapshot_t status;
    pxsys_system_status_snapshot_init(&status);
    (void)pxa_board_update_status(&status);
    if (battery_ != nullptr) {
        uint8_t level = 0;
        status.battery_valid = battery_->GetBatteryLevel(level);
        status.battery_percent = level;
        status.charging = battery_->IsCharging();
    }
    auto& wifi = pxa_wifi::Manager::GetInstance();
    const bool connected = wifi.IsConnected();
    status.network_connected = connected;
    status.network_type = connected ? PXSYS_NETWORK_WIFI : PXSYS_NETWORK_NONE;
    status.network_signal_level = connected ? SignalLevel(wifi.GetRssi()) : 0;
    status.wifi_supported = wifi_initialized_.load();
    status.wifi_enabled = wifi_initialized_.load() && wifi_enabled_.load();
    status.wifi_connected = connected;
    status.wifi_signal_level = status.network_signal_level;
    status.volume_supported = 1;
    status.volume_percent = volume();
    status.brightness_supported = 1;
    status.brightness_percent = brightness();
    (void)pxsys_system_status_service_update(
        pxsys_standard_system_status(system_), &status);
}

void PaiTouchHardware::ShowInitialFrame() {
    if (!lvgl_port_lock(1000)) return;
    lv_lock();
    lv_refr_now(display_);
    lv_unlock();
    lvgl_port_unlock();
    (void)zuowei_pai_touch::ParallelSoftwareRotationFlush::WaitForPendingTransfers(
        pdMS_TO_TICKS(250));
    SetBrightness(brightness());
}

void IRAM_ATTR PaiTouchHardware::TouchInterrupt(esp_lcd_touch_handle_t tp) {
    auto* self = static_cast<PaiTouchHardware*>(tp->config.user_data);
    if (self == nullptr) return;
    self->touch_irq_pending_.store(true, std::memory_order_release);
    // Wake the LVGL task so all pointer indevs sample the new report now
    // instead of waiting for their next polling period.
    (void)lvgl_port_task_wake(LVGL_PORT_EVENT_TOUCH, nullptr);
}

void PaiTouchHardware::ReadPhysicalPointer(lv_indev_t* indev,
                                           lv_indev_data_t* data) {
    auto* self = static_cast<PaiTouchHardware*>(lv_indev_get_driver_data(indev));
    if (self == nullptr || data == nullptr) return;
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
    portENTER_CRITICAL(&self->touch_lock_);
    bool injected = self->injected_mode_;
    portEXIT_CRITICAL(&self->touch_lock_);
    if (!injected &&
        (self->touch_irq_pending_.exchange(false, std::memory_order_acquire) ||
         now_us - self->touch_last_poll_us_ >=
             static_cast<int64_t>(kTouchPollMs) * 1000)) {
        self->PollTouchController();
    }

    portENTER_CRITICAL(&self->touch_lock_);
    injected = self->injected_mode_;
    bool any_physical = false;
    for (int i = 0; i < kTouchMaxPointers; ++i)
        any_physical |= self->touch_slot_pressed_[i];
    if (!injected && !any_physical) self->rotation_touch_blocked_ = false;
    const bool pressed = self->touch_slot_pressed_[slot] &&
        !self->rotation_touch_blocked_ && self->screen_enabled_.load();
    const bool transition = pressed != self->touch_logged_pressed_[slot];
    self->touch_logged_pressed_[slot] = pressed;
    data->point = self->touch_slot_point_[slot];
    if (!injected && self->parallel_rotation_) {
        uint32_t x, y;
        pxa_display_native_to_logical(PAI_DISPLAY_HEIGHT, PAI_DISPLAY_WIDTH,
            (1 + self->display_rotation_.load()) & 3,
            data->point.x, data->point.y, &x, &y);
        data->point = {int32_t(x), int32_t(y)};
    }
    data->state = pressed ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
    const uint8_t bit = uint8_t{1} << slot;
    const bool cancelled = (self->injected_cancels_ & bit) != 0;
    self->injected_cancels_ &= ~bit;
    self->injected_pending_samples_ &= ~bit;
    bool any_pressed = false;
    for (int i = 0; i < kTouchMaxPointers; ++i)
        any_pressed |= self->touch_slot_pressed_[i];
    if (!any_pressed && !self->injected_pending_samples_) self->injected_mode_ = false;
    portEXIT_CRITICAL(&self->touch_lock_);
    // Executed by the LVGL owner task: CANCEL emits PRESS_LOST, never UP/tap.
    if (cancelled) lv_indev_wait_release(indev);
    if (transition) {
        if (!injected)
            ESP_LOGI(kTag, "lvgl pointer %d %s x=%d y=%d", slot,
                     pressed ? "down" : "up", (int)data->point.x,
                     (int)data->point.y);
    }
    if (pressed) self->last_touch_activity_us_.store(now_us);
}

void PaiTouchHardware::PollTouchController() {
    touch_last_poll_us_ = esp_timer_get_time();
    if (touch_ == nullptr) return;
    if (esp_lcd_touch_read_data(touch_) != ESP_OK) {
        if (touch_last_poll_us_ - touch_last_report_us_ >=
            kTouchReleaseTimeoutUs) {
            portENTER_CRITICAL(&touch_lock_);
            if (!injected_mode_) {
                for (int slot = 0; slot < kTouchMaxPointers; ++slot)
                    touch_slot_pressed_[slot] = false;
            }
            portEXIT_CRITICAL(&touch_lock_);
        }
        return;
    }
    touch_last_report_us_ = touch_last_poll_us_;

    esp_lcd_touch_point_data_t points[kTouchMaxPointers] = {};
    uint8_t point_count = 0;
    if (esp_lcd_touch_get_data(touch_, points, &point_count,
                               kTouchMaxPointers) != ESP_OK) {
        return;
    }
    if (point_count > kTouchMaxPointers) point_count = kTouchMaxPointers;

    // Log contact-count transitions only; the poll runs at 200 Hz.
    if (point_count != touch_reported_points_) {
        touch_reported_points_ = point_count;
        ESP_LOGI(kTag,
                 "touch contacts=%u p0=(x=%u y=%u id=%u) p1=(x=%u y=%u id=%u)",
                 point_count, points[0].x, points[0].y, points[0].track_id,
                 points[1].x, points[1].y, points[1].track_id);
    }

    bool slot_seen[kTouchMaxPointers] = {};
    portENTER_CRITICAL(&touch_lock_);
    // An injection can arrive while the controller I2C read is in progress.
    if (injected_mode_) {
        portEXIT_CRITICAL(&touch_lock_);
        return;
    }
    for (uint8_t i = 0; i < point_count; ++i) {
        const uint8_t track_id = points[i].track_id;
        int slot = -1;
        for (int candidate = 0; candidate < kTouchMaxPointers; ++candidate) {
            if (touch_slot_pressed_[candidate] && !slot_seen[candidate] &&
                touch_slot_id_[candidate] == track_id) {
                slot = candidate;
                break;
            }
        }
        for (int candidate = 0; slot < 0 && candidate < kTouchMaxPointers;
             ++candidate) {
            if (!touch_slot_pressed_[candidate] && !slot_seen[candidate]) {
                slot = candidate;
                break;
            }
        }
        if (slot < 0) continue;
        slot_seen[slot] = true;
        touch_slot_pressed_[slot] = true;
        touch_slot_id_[slot] = track_id;
        touch_slot_point_[slot].x = points[i].x;
        touch_slot_point_[slot].y = points[i].y;
    }
    for (int slot = 0; slot < kTouchMaxPointers; ++slot) {
        if (!slot_seen[slot]) touch_slot_pressed_[slot] = false;
    }
    portEXIT_CRITICAL(&touch_lock_);
}

bool PaiTouchHardware::RouteInjectedPointerDown() {
    if (screen_enabled_.load()) return true;
    SetScreenEnabled(true);
    return false;
}

bool PaiTouchHardware::InjectPointer(uint8_t id, uint16_t x, uint16_t y,
                                     bool pressed) {
    uint16_t width, height;
    DisplaySize(&width, &height);
    if (display_ == nullptr || id >= kTouchMaxPointers ||
        physical_pointers_[id] == nullptr || x >= width || y >= height) return false;
    // The parallel pipeline accepts logical debug pixels directly. Only the
    // legacy LVGL rotation fallback expects raw controller coordinates.
    const display_input::Point raw = parallel_rotation_ ? display_input::Point{x, y} : display_input::LogicalToRaw(
        x, y, lv_display_get_original_horizontal_resolution(display_),
        lv_display_get_original_vertical_resolution(display_),
        display_input::Rotation::k270);
    portENTER_CRITICAL(&touch_lock_);
    if (!injected_mode_) {
        // Do not steal a user's physical gesture for a synthetic session.
        for (int i = 0; i < kTouchMaxPointers; ++i) {
            if (touch_slot_pressed_[i] || touch_logged_pressed_[i]) {
                portEXIT_CRITICAL(&touch_lock_);
                return false;
            }
        }
        injected_mode_ = true;
    }
    const uint8_t bit = uint8_t{1} << id;
    // Never overwrite a sample that the LVGL owner task has not read yet.
    if (injected_pending_samples_ & bit) {
        portEXIT_CRITICAL(&touch_lock_);
        return false;
    }
    touch_slot_point_[id] = {raw.x, raw.y};
    touch_slot_pressed_[id] = pressed;
    injected_pending_samples_ |= bit;
    portEXIT_CRITICAL(&touch_lock_);
    (void)lvgl_port_task_wake(LVGL_PORT_EVENT_TOUCH, nullptr);
    return WaitForInjectedPointer(id);
}

bool PaiTouchHardware::CancelInjectedPointer(uint8_t id) {
    if (id >= kTouchMaxPointers || physical_pointers_[id] == nullptr) return false;
    portENTER_CRITICAL(&touch_lock_);
    if (injected_mode_) {
        const uint8_t bit = uint8_t{1} << id;
        touch_slot_pressed_[id] = false;
        injected_pending_samples_ |= bit;
        injected_cancels_ |= bit;
    }
    portEXIT_CRITICAL(&touch_lock_);
    (void)lvgl_port_task_wake(LVGL_PORT_EVENT_TOUCH, nullptr);
    return WaitForInjectedPointer(id);
}

bool PaiTouchHardware::WaitForInjectedPointer(uint8_t id) {
    const uint8_t bit = uint8_t{1} << id;
    const int64_t deadline = esp_timer_get_time() + 1000000;
    do {
        portENTER_CRITICAL(&touch_lock_);
        const bool pending = (injected_pending_samples_ & bit) != 0;
        portEXIT_CRITICAL(&touch_lock_);
        if (!pending) return true;
        // Only the PXADB task waits. UI callbacks always run on LVGL's task;
        // gameplay and physical input do not use this synchronization path.
        vTaskDelay(1);
    } while (esp_timer_get_time() < deadline);
    return false;
}

bool PaiTouchHardware::RouteInjectedKey(pxadb::TestControlKey key) {
    if (WakeScreenOnKeyPress()) return true;
    switch (key) {
        case pxadb::TestControlKey::kBack:
            NavigateBack();
            return true;
        case pxadb::TestControlKey::kHome:
            NavigateHome();
            return true;
        case pxadb::TestControlKey::kVolumeUp:
            if (pxa_host_captures_volume_keys() && pxa_host_post_key(PXA_HOST_KEY_VOLUME_UP))
                return pxa_host_post_key(PXA_HOST_KEY_VOLUME_UP_RELEASED);
            SetVolume(std::min<int>(100, volume() + 10));
            return true;
        case pxadb::TestControlKey::kVolumeDown:
            if (pxa_host_captures_volume_keys() && pxa_host_post_key(PXA_HOST_KEY_VOLUME_DOWN))
                return pxa_host_post_key(PXA_HOST_KEY_VOLUME_DOWN_RELEASED);
            SetVolume(volume() > 10 ? volume() - 10 : 0);
            return true;
    }
    return false;
}

bool PaiTouchHardware::CaptureRgb565(
    uint16_t* pixels, size_t pixel_count, bool after_present,
    pxadb::TestControlCaptureInfo* info) {
    if (info == nullptr) return false;
    zuowei_pai_touch::ParallelSoftwareRotationFlush::CompletedFrameInfo frame;
    if (!zuowei_pai_touch::ParallelSoftwareRotationFlush::SnapshotCompletedFrame(
            pixels, pixel_count, after_present, pdMS_TO_TICKS(1000), &frame)) {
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

bool PaiTouchHardware::ConfigurePxadbControls() {
    pxadb::PowerControlAdapter power_adapter;
    power_adapter.context = this;
    power_adapter.power_off = [](void* context) {
        return static_cast<PaiTouchHardware*>(context)->RequestPowerOff();
    };
    if (pxadb::ConfigurePowerControl(&power_adapter) != ESP_OK) return false;

    pxadb::TestControlAdapter adapter;
    adapter.context = this;
    adapter.width = PAI_DISPLAY_WIDTH;
    adapter.height = PAI_DISPLAY_HEIGHT;
    adapter.max_pointers = kTouchMaxPointers;
    adapter.presentation_fps_x10 = [](void*) {
        return pxa_board_performance_refresh();
    };
    adapter.display_size = [](void* context, uint16_t* width, uint16_t* height) {
        static_cast<PaiTouchHardware*>(context)->DisplaySize(width, height);
    };
    adapter.set_input_takeover_callback = [](void* context,
        pxadb::TestControlTakeoverCallback callback, void* callback_context) {
        auto* self = static_cast<PaiTouchHardware*>(context);
        portENTER_CRITICAL(&self->touch_lock_);
        self->input_takeover_ = callback;
        self->input_takeover_context_ = callback_context;
        portEXIT_CRITICAL(&self->touch_lock_);
    };
    adapter.route_pointer_down = [](void* context) {
        return static_cast<PaiTouchHardware*>(context)
            ->RouteInjectedPointerDown();
    };
    adapter.inject_pointer = [](void* context, uint8_t id, uint16_t x, uint16_t y,
                                bool pressed) {
        return static_cast<PaiTouchHardware*>(context)
            ->InjectPointer(id, x, y, pressed);
    };
    adapter.cancel_pointer = [](void* context, uint8_t id) {
        return static_cast<PaiTouchHardware*>(context)
            ->CancelInjectedPointer(id);
    };
    adapter.route_key = [](void* context, pxadb::TestControlKey key) {
        return static_cast<PaiTouchHardware*>(context)->RouteInjectedKey(key);
    };
    adapter.capture_rgb565 = [](
        void* context, uint16_t* pixels, size_t pixel_count,
        bool after_present, pxadb::TestControlCaptureInfo* info) {
        return static_cast<PaiTouchHardware*>(context)->CaptureRgb565(
            pixels, pixel_count, after_present, info);
    };
    const esp_err_t result = pxadb::ConfigureTestControl(&adapter);
    return result == ESP_OK || result == ESP_ERR_NOT_SUPPORTED;
}

bool PaiTouchHardware::RequestPowerOff() {
    if (xTaskCreate(
            [](void* context) {
                static_cast<PaiTouchHardware*>(context)->PowerOff();
            },
            "power_off", 3072, this, 4, nullptr) == pdPASS)
        return true;
    ESP_LOGE(kTag, "Cannot create power-off task");
    return false;
}

void PaiTouchHardware::ScheduleStatusUpdate() {
    if (system_ == nullptr || status_update_pending_.exchange(true)) return;
    lv_lock();
    lv_async_call(StatusOnLvgl, this);
    lv_unlock();
}

void PaiTouchHardware::StatusTimer(void* context) {
    static_cast<PaiTouchHardware*>(context)->ScheduleStatusUpdate();
}

void PaiTouchHardware::StatusOnLvgl(void* context) {
    auto* self = static_cast<PaiTouchHardware*>(context);
    self->status_update_pending_.store(false);
    self->PublishStatus();
}

void PaiTouchHardware::SetScreenEnabled(bool enabled) {
    const bool previous = screen_enabled_.exchange(enabled);
    if (previous == enabled) return;
    pxa_esp_surface_set_display_unlocked(false);
    if (!enabled) (void)pxa_host_set_display_interactive(false);
    if (!enabled) {
        ApplyBacklight();
    }
    lv_lock();
    const lv_result_t result = lv_async_call(
        [](void* context) {
            auto* self = static_cast<PaiTouchHardware*>(context);
            if (self->reference_ui_ != nullptr)
                (void)pxsys_reference_lvgl_set_locked(self->reference_ui_, true);
            if (!self->screen_enabled_.load()) return;
            lv_display_trigger_activity(self->display_);
            self->SetIdleDim(false, 100);
            if (self->display_ != nullptr) lv_refr_now(self->display_);
            self->SetBrightness(self->brightness_.load() == 0
                                    ? 75
                                    : self->brightness_.load());
        },
        this);
    lv_unlock();
    if (result != LV_RESULT_OK)
        ESP_LOGE(kTag, "Cannot schedule screen %s",
                 enabled ? "wake" : "lock");
}

bool PaiTouchHardware::WakeScreenOnKeyPress() {
    if (!screen_enabled_.load()) {
        SetScreenEnabled(true);
        return true;
    }
    if (idle_dim_percent_.load() == 100) return false;
    lv_lock();
    if (display_ != nullptr) lv_display_trigger_activity(display_);
    SetIdleDim(false, 100);
    lv_unlock();
    return true;
}

void PaiTouchHardware::ToggleScreen() {
    SetScreenEnabled(!screen_enabled_.load());
}

bool PaiTouchHardware::IsTouchInteractionRecent() const {
    const int64_t last_touch_us = last_touch_activity_us_.load();
    return last_touch_us != 0 &&
           esp_timer_get_time() - last_touch_us <= kPowerButtonTouchGuardUs;
}

void PaiTouchHardware::HandlePowerButtonPressDown() {
    power_button_woke_screen_ = WakeScreenOnKeyPress();
    power_button_pressed_at_us_ = esp_timer_get_time();
    power_button_long_press_ = false;
    power_button_ignored_ =
        !power_button_woke_screen_ && IsTouchInteractionRecent();
}

void PaiTouchHardware::HandlePowerButtonLongPress() {
    if (power_button_woke_screen_ || power_button_ignored_ ||
        IsTouchInteractionRecent()) {
        power_button_ignored_ = true;
        return;
    }
    power_button_long_press_ = true;
    lv_lock();
    const lv_result_t result = lv_async_call(
        [](void* context) {
            auto* self = static_cast<PaiTouchHardware*>(context);
            if (self->reference_ui_ != nullptr)
                (void)pxsys_reference_lvgl_show_power_menu(self->reference_ui_);
        },
        this);
    lv_unlock();
    if (result != LV_RESULT_OK)
        ESP_LOGE(kTag, "Cannot schedule power menu");
}

void PaiTouchHardware::HandlePowerButtonPressUp() {
    const int64_t pressed_at_us = power_button_pressed_at_us_;
    const int64_t duration_us = pressed_at_us == 0
                                    ? 0
                                    : esp_timer_get_time() - pressed_at_us;
    power_button_pressed_at_us_ = 0;
    if (power_button_woke_screen_) {
        power_button_woke_screen_ = false;
        power_button_ignored_ = false;
        return;
    }
    if (power_button_long_press_) {
        power_button_long_press_ = false;
        power_button_ignored_ = false;
        return;
    }
    if (power_button_ignored_ || IsTouchInteractionRecent() ||
        duration_us < kPowerButtonMinPressUs) {
        ESP_LOGW(kTag, "Ignored power-button ADC event: duration_us=%lld",
                 static_cast<long long>(duration_us));
        power_button_ignored_ = false;
        return;
    }
    ESP_LOGI(kTag, "Power-button short press: duration_ms=%lld",
             static_cast<long long>(duration_us / 1000));
    ToggleScreen();
}

void PaiTouchHardware::OnLockChanged(bool locked) {
    const bool interactive = !locked && screen_enabled_.load();
    pxa_esp_surface_set_display_unlocked(interactive);
    (void)pxa_host_set_display_interactive(interactive);
}

void PaiTouchHardware::NavigateBack() {
    if (!screen_enabled_.load()) {
        SetScreenEnabled(true);
        return;
    }
    if (reference_ui_ != nullptr &&
        pxsys_reference_lvgl_is_locked(reference_ui_))
        return;
    lv_lock();
    lv_async_call([](void* context) {
        auto* self = static_cast<PaiTouchHardware*>(context);
        if (self->system_ != nullptr) {
            pxsys_back_result_t result;
            (void)pxsys_task_manager_back(
                pxsys_standard_system_tasks(self->system_), &result);
        }
    }, this);
    lv_unlock();
}

void PaiTouchHardware::NavigateHome() {
    if (!screen_enabled_.load()) {
        SetScreenEnabled(true);
        return;
    }
    if (reference_ui_ != nullptr &&
        pxsys_reference_lvgl_is_locked(reference_ui_))
        return;
    lv_lock();
    lv_async_call([](void* context) {
        auto* self = static_cast<PaiTouchHardware*>(context);
        if (self->reference_ui_ != nullptr)
            (void)pxsys_reference_lvgl_home(self->reference_ui_);
    }, this);
    lv_unlock();
}

void PaiTouchHardware::EnterWifiProvisioning() {
    if (!wifi_initialized_.load()) return;
    wifi_enabled_.store(true);
    pxa_wifi::Manager::GetInstance().StartConfigAp();
    ESP_LOGI(kTag, "Wi-Fi provisioning AP requested (PaiTouch-xxxx)");
}

void PaiTouchHardware::PowerOff() {
    (void)pxa_host_prepare_shutdown(1200);
    (void)pxa_system_clock_save();
    ESP_LOGI(kTag, "Holding controller power-off signal on GPIO1");
    const ledc_timer_config_t timer = {
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .duty_resolution = LEDC_TIMER_10_BIT,
        .timer_num = LEDC_TIMER_1,
        .freq_hz = 1000,
        .clk_cfg = LEDC_AUTO_CLK,
        .deconfigure = false,
    };
    const ledc_channel_config_t channel = {
        .gpio_num = PAI_POWER_GPIO,
        .speed_mode = LEDC_LOW_SPEED_MODE,
        .channel = LEDC_CHANNEL_1,
        .intr_type = LEDC_INTR_DISABLE,
        .timer_sel = LEDC_TIMER_1,
        .duty = 512,
        .hpoint = 0,
        .flags = {.output_invert = false},
    };
    ESP_ERROR_CHECK(ledc_timer_config(&timer));
    ESP_ERROR_CHECK(ledc_channel_config(&channel));
    vTaskDelay(pdMS_TO_TICKS(600));
    ledc_stop(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_1, 0);
    gpio_reset_pin(PAI_POWER_GPIO);
    gpio_set_direction(PAI_POWER_GPIO, GPIO_MODE_OUTPUT);
    gpio_set_level(PAI_POWER_GPIO, 0);
    for (;;) vTaskDelay(portMAX_DELAY);
}

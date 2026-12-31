// SPDX-License-Identifier: Apache-2.0
#include "board.h"
#include "espp4_a_pixels.h"
#include <algorithm>
#include <cstring>
#include <driver/uart.h>
#include <driver/uart_vfs.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/idf_additions.h>
#include <soc/rtc.h>

extern "C" BaseType_t __real_xTaskCreatePinnedToCore(TaskFunction_t, const char*, uint32_t,
    void*, UBaseType_t, TaskHandle_t*, BaseType_t);
namespace {
// Keep the scheduler's initial main/idle stack writes at 200 MHz. On this
// P4 v3 board, starting those writes at 400 MHz can fault in valid internal
// SRAM. Restore the configured clock before any board peripherals start.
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
    // The supplier bus worker requests 2 KiB. Current IDF SDMMC/error paths
    // require more stack; adapt its public RTOS allocation without changing
    // the supplier archive or any other task's placement/priority.
    if (name && std::strncmp(name, "aicwf_sdio_bus", 14) == 0 && bytes < 6144) bytes = 6144;
    return __real_xTaskCreatePinnedToCore(entry, name, bytes, context, priority, task, core);
}

namespace espp4_a {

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
    // Route console and PXADB through one UART driver. Polled ROM/stdio TX
    // alongside buffered protocol TX can splice logs into screenshot frames.
    const uart_config_t console = {.baud_rate = CONFIG_ESP_CONSOLE_UART_BAUDRATE, .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE, .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE, .source_clk = UART_SCLK_DEFAULT};
    if (uart_param_config(UART_NUM_0, &console) != ESP_OK ||
        uart_set_pin(UART_NUM_0, CONFIG_ESP_CONSOLE_UART_TX_GPIO, CONFIG_ESP_CONSOLE_UART_RX_GPIO,
                     UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE) != ESP_OK ||
        uart_driver_install(UART_NUM_0, 4096, 0, 0, nullptr, 0) != ESP_OK) return false;
    uart_vfs_dev_use_driver(UART_NUM_0);
    if (restore_clock) {
        rtc_cpu_freq_config_t clock;
        rtc_clk_cpu_freq_get_config(&clock);
        if (clock.freq_mhz != CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ) return false;
        ESP_LOGI(kTag, "CPU clock: startup=200 MHz, runtime=%u MHz", unsigned(clock.freq_mhz));
    }
    if (!Carrier::InitializeTransport()) return false;
    // Let the TF power-off interval run while initializing the display.
    // Mount still waits for both the full discharge and the shared SDIO bus.
    sd_power_on_at_us_ = BeginSdPowerCycle();
    if (!InitializeDisplay()) return false;
    if constexpr (!Carrier::kDelayBacklight) InitialFrame();
    if (!StartRadio() || !InitializeInput()) return false;
    audio_ready_ = audio_.Initialize();
    if (!audio_ready_) ESP_LOGW(kTag, "Audio unavailable");
    if constexpr (Carrier::kDelayBacklight) {
        if (!WaitForRadio()) ESP_LOGW(kTag, "Radio startup timed out before enabling backlight");
        InitialFrame();
    }
    if (!Carrier::StartCamera()) ESP_LOGW(kTag, "Camera worker unavailable");
#if PXA_ESPP4_PPA_FILL
    pxa_esp_surface_set_fill_bands_callback(espp4_a_fill_bands, nullptr);
#endif
    if (!StartTasks()) return false;
    ESP_LOGI(kTag, "%s: %s %ux%u DSI 2 x %u Mbps / System key GPIO%d / UART0 %u",
             PXA_ESPP4_MODEL, panel_profile_->name, unsigned(Width()), unsigned(Height()),
             unsigned(panel_profile_->lane_mbps), int(kSystemKey), unsigned(CONFIG_ESP_CONSOLE_UART_BAUDRATE));
    if ((touch_ready_ || Carrier::kHasGamepad) && !RegisterInteraction())
        ESP_LOGW(kTag, "Physical input description unavailable");
    return true;
}

bool Board::StartTasks() {
#if CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM
    if constexpr (Carrier::kRasterWorker) {
        if (xTaskCreatePinnedToCoreWithCaps([](void* context) { static_cast<Board*>(context)->RasterLoop(); },
            "espp4_raster", 8192, this, 3, &raster_task_, 0, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) {
            raster_task_ = nullptr;
            ESP_LOGW(kTag, "Raster task unavailable; rendering on the UI task");
        }
    }
#endif
    pxa_esp_surface_set_frame_ready_callback([](void* context) {
        static_cast<Board*>(context)->FrameReady();
    }, this);
    if (xTaskCreatePinnedToCore([](void* c) { static_cast<Board*>(c)->Loop(); },
        // Nested native-widget redraws (for example Sibo's learning pages)
        // exceed 9 KiB in LVGL's style/event traversal.
        "espp4_ui", 16384, this, kUiTaskPriority, &ui_task_, 0) != pdPASS) return false;
    if (raster_task_) {
        pxa_esp_surface_set_raster_ready_callback([](void* context) {
            xTaskNotifyGive(static_cast<Board*>(context)->raster_task_);
        }, this);
    }
    return true;
}

bool Board::Lock(uint32_t ms) {
    if (!mutex_) return false;
    if (xSemaphoreTakeRecursive(mutex_, 0) == pdTRUE) return true;
    // Count only blocked requests. Recursive acquisitions never wait.
    display_waiters_.fetch_add(1, std::memory_order_relaxed);
    const bool acquired = xSemaphoreTakeRecursive(mutex_, ms ? pdMS_TO_TICKS(ms) : portMAX_DELAY) == pdTRUE;
    display_waiters_.fetch_sub(1, std::memory_order_relaxed);
    return acquired;
}

void Board::Loop() {
#if PXA_ESPP4_MAPPED_STORAGE
    MapInternalStorage();
#endif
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
            Carrier::PollPower();
            status_tick = lv_tick_get(); Status(); (void)pxa_board_performance_refresh();
        }
        if (lv_tick_elaps(scan_tick) >= 10000) {
            scan_tick = lv_tick_get();
            LogStatistics();
        }
        const int64_t timer_started = esp_timer_get_time();
        const uint32_t delay = lv_timer_handler();
        const uint32_t timer_us = esp_timer_get_time() - timer_started;
        lvgl_timer_us_ += timer_us;
        lvgl_timer_max_us_ = std::max(lvgl_timer_max_us_, timer_us);
        lv_unlock(); Unlock();
        // A pending frame notification makes ulTaskNotifyTake return immediately.
        // Give blocked input/capture tasks a turn before reacquiring the mutex.
        if (display_waiters_.load(std::memory_order_relaxed)) vTaskDelay(1);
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

bool Board::SetLevel(pxsys_level_control_t type, uint8_t percent) {
    if (type == PXSYS_LEVEL_CONTROL_BRIGHTNESS) {
        light_.SetPercent(percent); ApplyBacklight();
    } else if (type != PXSYS_LEVEL_CONTROL_VOLUME || !audio_ready_ || !audio_.SetVolume(percent)) return false;
    Status(); return true;
}

}  // namespace espp4_a

namespace {
using espp4_a::Board;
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
}  // namespace

extern "C" const pxa_board_port_t* pxa_board_selected(void) { return &port; }

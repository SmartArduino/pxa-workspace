// SPDX-License-Identifier: MIT
#include "t_deck.h"
#include <algorithm>
#include <ctime>
#include <driver/gpio.h>
#include <esp_log.h>
#include <esp_netif_sntp.h>
#include <esp_timer.h>
#include <pxa_wifi/manager.h>

namespace lilygo_t_deck {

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

}  // namespace lilygo_t_deck

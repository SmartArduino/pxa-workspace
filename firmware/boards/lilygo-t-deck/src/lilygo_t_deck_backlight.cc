// SPDX-License-Identifier: MIT
#include "lilygo_t_deck_backlight.h"
#include "lilygo_t_deck_config.h"
#include <algorithm>
#include <driver/gpio.h>
#include <esp_rom_sys.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

namespace {
// Timing from the published one-wire protocol: a low phase of 0.5 to 500 us
// is one step, more than about 2.5 ms switches off, and the driver needs
// 30 us at high level after switching on before it accepts steps.
constexpr uint32_t kOffMs = 4, kReadyUs = 40, kPulseUs = 3;
portMUX_TYPE pulse_lock = portMUX_INITIALIZER_UNLOCKED;
SemaphoreHandle_t apply_lock;
}

bool LilygoTDeckBacklight::Initialize(uint8_t initial_percent) {
    const auto pin = gpio_num_t(lilygo_t_deck::kLcdBacklight);
    const gpio_config_t config = {
        .pin_bit_mask = 1ULL << lilygo_t_deck::kLcdBacklight, .mode = GPIO_MODE_OUTPUT,
    };
    if (!apply_lock) apply_lock = xSemaphoreCreateMutex();
    // Stay dark until the first complete frame has reached the panel.
    if (!apply_lock || gpio_set_level(pin, 0) != ESP_OK || gpio_config(&config) != ESP_OK)
        return false;
    SetPercent(initial_percent);
    level_ = 0;
    ready_ = true;
    return true;
}

void LilygoTDeckBacklight::Apply(bool screen_enabled) {
    using namespace lilygo_t_deck;
    if (!ready_) return;
    const int percent = screen_enabled
        ? std::min<int>(brightness_.load(), idle_dim_percent_.load()) : 0;
    // A lit screen never drops below the lowest level: 0 % from the slider or
    // the idle policy means "as dark as possible", not a black screen.
    const int target = !screen_enabled ? 0 : std::max(BacklightLevel(percent), 1);
    const auto pin = gpio_num_t(kLcdBacklight);
    // Settings, the idle timer and wake-up paths run on different tasks.
    xSemaphoreTake(apply_lock, portMAX_DELAY);
    if (target == level_) {
        xSemaphoreGive(apply_lock);
        return;
    }
    if (target == 0) {
        gpio_set_level(pin, 0);
        vTaskDelay(pdMS_TO_TICKS(kOffMs));
        level_ = 0;
        xSemaphoreGive(apply_lock);
        return;
    }
    // An interrupt inside a low phase could stretch it into "off", so the
    // whole train (at most 15 short pulses) runs with interrupts masked.
    portENTER_CRITICAL(&pulse_lock);
    if (level_ == 0) {
        gpio_set_level(pin, 1);
        esp_rom_delay_us(kReadyUs);
        level_ = kBacklightLevels;
    }
    for (int pulse = BacklightPulses(level_, target); pulse > 0; --pulse) {
        gpio_set_level(pin, 0);
        esp_rom_delay_us(kPulseUs);
        gpio_set_level(pin, 1);
        esp_rom_delay_us(kPulseUs);
    }
    portEXIT_CRITICAL(&pulse_lock);
    level_ = target;
    xSemaphoreGive(apply_lock);
}

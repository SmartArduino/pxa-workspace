// SPDX-License-Identifier: MIT
#include "lilygo_t_deck_trackball.h"
#include <driver/gpio.h>
#include <esp_attr.h>
#include <esp_log.h>

namespace {
constexpr int kPins[LilygoTDeckTrackball::kDirections] = {
    lilygo_t_deck::kTrackballUp, lilygo_t_deck::kTrackballDown,
    lilygo_t_deck::kTrackballLeft, lilygo_t_deck::kTrackballRight,
};

void IRAM_ATTR OnEdge(void* counter) {
    static_cast<std::atomic<uint32_t>*>(counter)->fetch_add(1, std::memory_order_relaxed);
}
}

bool LilygoTDeckTrackball::Initialize() {
    using namespace lilygo_t_deck;
    uint64_t mask = 0;
    for (const int pin : kPins) mask |= 1ULL << pin;
    const gpio_config_t directions = {
        .pin_bit_mask = mask, .mode = GPIO_MODE_INPUT, .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE, .intr_type = GPIO_INTR_ANYEDGE,
    };
    const gpio_config_t click = {
        .pin_bit_mask = 1ULL << kTrackballClick, .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE, .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    if (gpio_config(&directions) != ESP_OK || gpio_config(&click) != ESP_OK) return false;
    // Another component may already own the shared per-pin ISR service.
    const auto service = gpio_install_isr_service(0);
    if (service != ESP_OK && service != ESP_ERR_INVALID_STATE) return false;
    for (int i = 0; i < kDirections; ++i)
        if (gpio_isr_handler_add(gpio_num_t(kPins[i]), OnEdge, &edges_[i]) != ESP_OK) return false;
    ESP_LOGI("tdeck_trackball", "Trackball: up=%d down=%d left=%d right=%d click=%d",
             kTrackballUp, kTrackballDown, kTrackballLeft, kTrackballRight, kTrackballClick);
    return true;
}

uint32_t LilygoTDeckTrackball::Take(Direction direction) {
    const uint32_t total = edges_[direction].load(std::memory_order_relaxed);
    const uint32_t edges = total - taken_[direction];
    taken_[direction] = total;
    return edges;
}

bool LilygoTDeckTrackball::Pressed() const {
    return gpio_get_level(gpio_num_t(lilygo_t_deck::kTrackballClick)) == 0;
}

#pragma once
// SPDX-License-Identifier: MIT
#include <atomic>
#include <cstdint>

namespace lilygo_t_deck {
inline constexpr int kBacklightLevels = 16;

// The dimmer counts short low pulses: each one lowers the brightness by one of
// sixteen levels and wraps from the lowest back to the highest.
constexpr int BacklightPulses(int from_level, int to_level) {
    return (from_level - to_level + kBacklightLevels) % kBacklightLevels;
}

// 0 % switches the light off; any other value keeps at least the lowest level.
constexpr int BacklightLevel(int percent) {
    if (percent <= 0) return 0;
    if (percent >= 100) return kBacklightLevels;
    const int level = (percent * kBacklightLevels + 99) / 100;
    return level < 1 ? 1 : level;
}
static_assert(BacklightPulses(16, 16) == 0 && BacklightPulses(16, 1) == 15);
static_assert(BacklightPulses(3, 4) == 15 && BacklightPulses(1, 16) == 1);
static_assert(BacklightLevel(1) == 1 && BacklightLevel(50) == 8 && BacklightLevel(100) == 16);
}

// Backlight on GPIO42 through an AW9364 one-wire dimmer. PWM does not work on
// this pin: every low phase would be counted as a brightness step.
class LilygoTDeckBacklight {
public:
    bool Initialize(uint8_t initial_percent = 75);
    void SetPercent(uint8_t percent) { brightness_.store(percent > 100 ? 100 : percent); }
    // `enabled == false` restores the user's brightness.
    void SetIdleDim(bool enabled, uint8_t percent) {
        idle_dim_percent_.store(enabled ? (percent > 100 ? 100 : percent) : 100);
    }
    // Call after any change and whenever the screen is switched on or off.
    void Apply(bool screen_enabled);
    uint8_t percent() const { return brightness_.load(); }
private:
    std::atomic<uint8_t> brightness_{75}, idle_dim_percent_{100};
    int level_ = 0; // 0 = off, 1..16 as latched by the dimmer
    bool ready_ = false;
};

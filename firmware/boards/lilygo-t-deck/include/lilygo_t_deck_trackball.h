#pragma once
// SPDX-License-Identifier: MIT
#include "lilygo_t_deck_config.h"
#include <atomic>

// Four hall sensors pulse while the ball rolls; they are not held levels.
// Edges are counted in a GPIO interrupt and turned into steps by the UI loop.
class LilygoTDeckTrackball {
public:
    enum Direction { kUp, kDown, kLeft, kRight, kDirections };
    bool Initialize();
    // Edges seen on one direction since the previous call.
    uint32_t Take(Direction direction);
    bool Pressed() const;
private:
    std::atomic<uint32_t> edges_[kDirections]{};
    uint32_t taken_[kDirections]{};
};

namespace lilygo_t_deck {
// Turns counted events (trackball steps, keyboard key presses) into button
// presses that every consumer can observe: LVGL focus navigation needs a press
// and a release in separate polls, a game samples the pad once per frame.
class ButtonPulses {
public:
    static constexpr uint32_t kPressMs = 45, kGapMs = 20;
    static constexpr uint8_t kMaxQueued = 3;
    void Queue(uint32_t buttons) {
        for (size_t i = 0; i < kControllerButtons; ++i)
            if ((buttons & (1u << i)) && queued_[i] < kMaxQueued) ++queued_[i];
    }
    uint32_t Update(uint32_t now_ms) {
        uint32_t pressed = 0;
        for (size_t i = 0; i < kControllerButtons; ++i) {
            const uint32_t elapsed = now_ms - since_[i];
            if (state_[i] == kPressed && elapsed >= kPressMs) {
                state_[i] = kGap;
                since_[i] = now_ms;
            } else if (state_[i] == kGap && elapsed >= kGapMs) state_[i] = kIdle;
            if (state_[i] == kIdle && queued_[i]) {
                --queued_[i];
                state_[i] = kPressed;
                since_[i] = now_ms;
            }
            if (state_[i] == kPressed) pressed |= 1u << i;
        }
        return pressed;
    }
    bool pending() const {
        for (size_t i = 0; i < kControllerButtons; ++i)
            if (queued_[i] || state_[i] != kIdle) return true;
        return false;
    }
    void Clear() { *this = {}; }
private:
    enum State : uint8_t { kIdle, kPressed, kGap };
    State state_[kControllerButtons]{};
    uint8_t queued_[kControllerButtons]{};
    uint32_t since_[kControllerButtons]{};
};

// Accumulates sensor edges into navigation steps. A stray edge expires instead
// of adding up with one that arrives much later.
class TrackballSteps {
public:
    uint32_t Update(uint32_t edges, uint32_t edges_per_step, uint32_t now_ms) {
        if (edges) changed_ = now_ms;
        else if (pending_ && now_ms - changed_ >= 300) pending_ = 0;
        pending_ += edges;
        const uint32_t steps = edges_per_step ? pending_ / edges_per_step : pending_;
        pending_ -= steps * (edges_per_step ? edges_per_step : 1);
        return steps;
    }
private:
    uint32_t pending_ = 0, changed_ = 0;
};
}

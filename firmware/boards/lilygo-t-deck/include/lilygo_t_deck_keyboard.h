#pragma once
// SPDX-License-Identifier: MIT
#include "lilygo_t_deck_config.h"
#include <driver/i2c_master.h>

// The keyboard is a separate ESP32-C3 answering at 0x55. In its default key
// mode every one-byte read returns the ASCII code of the last key press, or
// zero when nothing is pending; there are no release events.
class LilygoTDeckKeyboard {
public:
    bool Initialize(i2c_master_bus_handle_t bus);
    // One pending key or zero. Probes instead of reading while the keyboard
    // does not answer, so a missing keyboard cannot stall the UI loop.
    uint8_t Poll(uint32_t now_ms);
    bool online() const { return online_; }
private:
    i2c_master_bus_handle_t bus_ = nullptr;
    i2c_master_dev_handle_t device_ = nullptr;
    static constexpr uint8_t kMaxFailures = 5;
    bool online_ = false, announced_ = false;
    uint8_t failures_ = 0;
    uint32_t poll_tick_ = 0, probe_tick_ = 0;
};

namespace lilygo_t_deck {
inline constexpr uint8_t kKeyBackspace = 0x08, kKeyEnter = 0x0d;
inline constexpr uint8_t kKeyAltC = 0x0c; // sent by the stock keyboard firmware

// Keys reach a controller only as short presses, so the map favours menus and
// turn-based games. Returns zero for keys without a controller meaning.
constexpr uint32_t ControllerKey(uint8_t key, bool native_navigation) {
    if (key >= 'A' && key <= 'Z') key = uint8_t(key - 'A' + 'a');
    switch (key) {
        case 'w': return Up;
        case 's': return Down;
        case 'a': return Left;
        case 'd': return Right;
        case 'k': return A;
        case 'j': return B;
        case 'i': return X;
        case 'u': return Y;
        case 'q': return L;
        case 'e': return R;
        case kKeyEnter: return native_navigation ? A : Start;
        case ' ': return native_navigation ? A : Select;
        default: return 0;
    }
}
}

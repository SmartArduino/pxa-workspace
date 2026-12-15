#pragma once
// SPDX-License-Identifier: MIT
#include "lilygo_t_deck_config.h"

namespace lilygo_t_deck {
// Canvas applications may own controller input without a visible Surface.
// Native modal/IME scopes always take priority over an app subscription.
inline bool NativeNavigation(bool modal, bool app_controller, bool surface_visible) {
    return modal || (!app_controller && !surface_visible);
}

// The trackball click is the only held switch on the board.
class Debouncer {
public:
    uint32_t Update(uint32_t raw, uint32_t now_ms) {
        raw &= kControllerMask;
        const uint32_t changed = raw ^ candidate_;
        candidate_ = raw;
        for (size_t i = 0; i < kControllerButtons; ++i) {
            const uint32_t bit = 1u << i;
            if (changed & bit) changed_at_[i] = now_ms;
            if (now_ms - changed_at_[i] >= 12)
                stable_ = (stable_ & ~bit) | (candidate_ & bit);
        }
        return stable_;
    }
private:
    uint32_t candidate_ = 0, stable_ = 0;
    std::array<uint32_t, kControllerButtons> changed_at_{};
};
}

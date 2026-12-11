#pragma once
#include <cstdint>

enum class KorvoNavigationAction { None, Back, Home, Recents };
enum class KorvoNavigationButton { Set, Mode };

class KorvoNavigationKey {
public:
    // Wait for 100 ms of idle ladder voltage before accepting the first press.
    bool ready(bool released, int64_t now_us) {
        if (!armed_) {
            if (!released) released_since_us_ = -1;
            else if (released_since_us_ < 0) released_since_us_ = now_us;
            else if (now_us - released_since_us_ >= 100000) armed_ = true;
        }
        return armed_;
    }
    // Called with debounced edges. Each release can dispatch at most one action.
    void press(int64_t now_us) {
        if (armed_ && pressed_since_us_ < 0) pressed_since_us_ = now_us;
    }

    KorvoNavigationAction release(KorvoNavigationButton button, int64_t now_us) {
        if (pressed_since_us_ < 0) return KorvoNavigationAction::None;
        const bool held = now_us - pressed_since_us_ >= 700000;
        pressed_since_us_ = -1;
        if (button == KorvoNavigationButton::Set)
            return held ? KorvoNavigationAction::None : KorvoNavigationAction::Back;
        return held ? KorvoNavigationAction::Recents : KorvoNavigationAction::Home;
    }

private:
    int64_t pressed_since_us_ = -1;
    int64_t released_since_us_ = -1;
    bool armed_ = false;
};

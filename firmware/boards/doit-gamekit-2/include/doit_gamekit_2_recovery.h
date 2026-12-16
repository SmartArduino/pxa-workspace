#pragma once
#include <cstdint>

namespace doit_gamekit_2 {
// A static screen is normal. Only a validated register channel can diagnose
// a lost panel configuration. A write failure is independent of read support.
class PanelHealth {
public:
    static constexpr bool Valid(uint8_t power, uint8_t format, uint8_t orientation, uint8_t madctl) {
        return (power & 0x1c) == 0x1c && (format & 7) == 5 &&
               (orientation & 0xfc) == madctl;
    }
    bool Observe(bool good) {
        if (good) {
            faults_ = 0;
            if (successes_ < 2) ++successes_;
            if (successes_ == 2) armed_ = true;
        } else {
            successes_ = 0;
            if (armed_ && ++faults_ >= 3) {
                *this = {};
                return true;
            }
        }
        return false;
    }
    bool armed() const { return armed_; }
private:
    uint8_t successes_ = 0, faults_ = 0;
    bool armed_ = false;
};
}

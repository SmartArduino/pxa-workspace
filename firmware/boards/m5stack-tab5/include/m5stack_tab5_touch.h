// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <span>

namespace m5stack_tab5 {
constexpr unsigned kTouchPointers = 5;
struct TouchContact {
    uint16_t x = 0, y = 0;
    bool pressed = false;
};
using TouchReport = std::array<TouchContact, kTouchPointers>;

constexpr uint16_t kGt911StatusRegister = 0x814e;
constexpr uint16_t kGt911PointsRegister = 0x814f;
constexpr size_t kGt911PointBytes = 8;

// GT911 coordinate records: track id, little-endian X and Y, contact size and
// one reserved byte. The track id is the finger's identity and selects its
// slot. Records of ids this port has no slot for are ignored.
inline bool DecodeGt911Touch(std::span<const uint8_t> bytes, uint16_t width,
                             uint16_t height, TouchReport& report) {
    if (bytes.size() % kGt911PointBytes || bytes.size() > kTouchPointers * kGt911PointBytes)
        return false;
    TouchReport next{};
    for (size_t i = 0; i < bytes.size() / kGt911PointBytes; ++i) {
        const auto* p = bytes.data() + i * kGt911PointBytes;
        // Controllers report the far edge as the full size; keep the contact.
        const uint16_t x = std::min<uint16_t>(uint16_t(p[2] << 8 | p[1]), width - 1);
        const uint16_t y = std::min<uint16_t>(uint16_t(p[4] << 8 | p[3]), height - 1);
        if (p[0] < next.size()) next[p[0]] = {x, y, true};
    }
    report = next;
    return true;
}

// IRQs wake the UI immediately; active contacts retain a bounded polling
// fallback. Idle controllers need only a health read, and NACKs back off.
// A controller without a usable IRQ passes irq_observed = false and is
// polled every 16 ms.
class TouchSchedule {
public:
    void Request() { requested_ = true; }
    bool Due(uint32_t now, bool active, bool asserted, bool irq_observed = true) const {
        const uint32_t elapsed = now - attempted_;
        if (retry_ms_) return requested_ && elapsed >= retry_ms_;
        return elapsed >= (requested_ ? 5u : active || asserted || !irq_observed ? 16u : 500u);
    }
    void Begin(uint32_t now) { attempted_ = now; requested_ = false; }
    void Complete(bool success) {
        if (success) { retry_ms_ = 0; return; }
        requested_ = true;
        retry_ms_ = retry_ms_ ? (retry_ms_ < 80 ? retry_ms_ * 2 : 160) : 10;
    }
    bool Failed() const { return retry_ms_ != 0; }
private:
    uint32_t attempted_ = 0;
    uint16_t retry_ms_ = 0;
    bool requested_ = true;
};

// ST7123 1.0.2 register layout from Espressif's Apache-2.0 driver. Register
// 0x14 contains fixed seven-byte finger slots. Keep their indices: compacting
// valid records loses identity when an earlier finger lifts or fingers cross.
inline bool DecodeTouch(std::span<const uint8_t> bytes, uint16_t width,
                        uint16_t height, TouchReport& report) {
    if (bytes.size() % 7 || bytes.size() > kTouchPointers * 7) return false;
    TouchReport next{};
    for (size_t i = 0; i < bytes.size() / 7; ++i) {
        const auto* p = bytes.data() + i * 7;
        if (!(p[0] & 0x80)) continue;
        const uint16_t x = std::min<uint16_t>(uint16_t((p[0] & 0x3f) << 8 | p[1]), width - 1);
        const uint16_t y = std::min<uint16_t>(uint16_t(p[2] << 8 | p[3]), height - 1);
        next[i] = {x, y, true};
    }
    report = next;
    return true;
}

// Read one coherent report per UI input pass, shared by all five LVGL indevs.
template<class Read>
bool ReadTouch(Read read, unsigned slots, uint16_t width, uint16_t height,
               TouchReport& report) {
    if (!slots || slots > kTouchPointers) return false;
    uint8_t status;
    if (!read(0x10, &status, 1)) return false;
    if (!(status & 8)) { report = {}; return true; }
    std::array<uint8_t, kTouchPointers * 7> bytes{};
    if (!read(0x14, bytes.data(), slots * 7)) return false;
    return DecodeTouch(std::span<const uint8_t>(bytes.data(), slots * 7), width, height, report);
}
} // namespace m5stack_tab5

// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "espp4_a_panel_id.h"
#include <array>
#include <cstdint>
#include <span>

namespace espp4_a {
constexpr unsigned kTouchPointers = 5;
struct TouchContact {
    uint16_t x = 0, y = 0;
    bool pressed = false;
};
using TouchReport = std::array<TouchContact, kTouchPointers>;

constexpr uint8_t kJadardAddress = 0x68;
constexpr uint32_t kJadardChipIdRegister = 0x40008076;
// The two RX captures use F3 + address + access type. JD9165T uses
// the plain four-byte register address and reports portrait coordinates.
constexpr bool IsRx(espp4_a_panel_id_t panel) {
    return panel == ESPP4_RX050T || panel == ESPP4_RX101Q;
}
constexpr std::array<uint8_t, 6> RxReportCommand(espp4_a_panel_id_t panel) {
    return {0xf3, 0x20, uint8_t(panel == ESPP4_RX101Q ? 2 : 1), 0x11, 0x20, 0x01};
}
constexpr uint32_t kJadardReportRegister = 0x20011120;
constexpr size_t kJadardReportBytes = 60;

// The supplier's I2C report has a count, two header bytes, and ten
// five-byte slots: big-endian X and Y followed by the pressure byte.
// Only the landscape JD9165T needs the axes swapped before system rotation.
inline bool DecodeJadardTouch(std::span<const uint8_t> bytes, uint16_t width,
                              uint16_t height, TouchReport& report, espp4_a_panel_id_t panel = ESPP4_JD9165T) {
    constexpr size_t slots = 10, header = 3, stride = 5;
    const bool swap_xy = panel == ESPP4_JD9165T;
    if (bytes.size() != kJadardReportBytes || bytes[0] > slots) return false;
    TouchReport next{};
    if (bytes[0] != 0) {
        unsigned active = 0;
        for (size_t i = 0; i < slots; ++i) {
            const auto* p = bytes.data() + header + i * stride;
            const uint16_t first = uint16_t(p[0] << 8 | p[1]);
            const uint16_t second = uint16_t(p[2] << 8 | p[3]);
            const uint16_t x = swap_xy ? second : first;
            const uint16_t y = swap_xy ? first : second;
            if (x == UINT16_MAX && y == UINT16_MAX) continue;
            if (x >= width || y >= height) return false;
            ++active;
            if (i < next.size()) next[i] = {x, y, true};
            // RX traces contain undefined trailing slots (e.g. 7F 7F 7F 7F)
            // after the reported contacts. Preserve holes before that point.
            if (IsRx(panel) && active == bytes[0]) break;
        }
        if (active != bytes[0]) return false;
    }
    report = next;
    return true;
}

enum class TouchRead { Ready, AwaitingCoordinates, Error };

template<class Read>
TouchRead ReadRxTouch(Read read, espp4_a_panel_id_t panel, uint16_t width, uint16_t height,
                 TouchReport& report) {
    const auto command = RxReportCommand(panel);
    std::array<uint8_t, kJadardReportBytes> bytes{};
    for (unsigned attempt = 0; attempt < 2; ++attempt) {
        if (!read(command, bytes)) return TouchRead::Error;
        if (DecodeJadardTouch(bytes, width, height, report, panel)) return TouchRead::Ready;
        // RX050T detects a finger on the cover before it has a position.
        // Check decoded slots first: slot zero can also be an ordinary hole.
        if (panel == ESPP4_RX050T && bytes[0] == 1 && bytes[1] == 0 && bytes[2] == 0xff &&
            bytes[3] == 0xff && bytes[4] == 0xff && bytes[5] == 0xff && bytes[6] == 0xff &&
            bytes[7] == 0) return TouchRead::AwaitingCoordinates;
    }
    return TouchRead::Error;
}

// A swipe entering from the cover glass may first register below the bar.
// Hold just that first press until its direction is known. Send a normal
// down/move pair so LVGL still owns hit testing and fullscreen reveal rules.
class RxTopPull {
public:
    void Cancel() { pending_ = false; }

    template<class Queue>
    bool Push(Queue& queue, unsigned id, TouchContact point, TouchContact previous,
              uint32_t now, bool single, bool allow_start, unsigned dpi,
              bool from_cover = false) {
        // Only a preceding RX050T pre-contact report can extend the strip.
        // Require a larger, predominantly vertical motion beyond the normal strip.
        if (allow_start && point.pressed && point.y >= dpi / 10 &&
            (point.y < dpi * 3 / 8 || (from_cover && point.y < dpi))) {
            first_ = point;
            since_ = now;
            id_ = id;
            pending_ = true;
            return true;
        }
        if (pending_ && id == id_) {
            const int dx = int(point.x) - first_.x;
            const int dy = int(point.y) - first_.y;
            const bool late = first_.y >= dpi * 3 / 8;
            const int slop = int(dpi / (late ? 10 : 20));
            const int lateral = (dx < 0 ? -dx : dx) * (late ? 2 : 1);
            if (point.pressed && single && now - since_ <= 55) {
                if (dy >= slop && dy > lateral) first_.y = 1;
                else if (dy > -slop && dy < slop && dx > -slop && dx < slop) return true;
            }
            pending_ = false;
            if (!queue.Push(id, first_.x, first_.y, true)) return false;
        }
        const auto& position = point.pressed ? point : previous;
        return queue.Push(id, position.x, position.y, point.pressed);
    }
private:
    TouchContact first_{};
    uint32_t since_ = 0;
    unsigned id_ = 0;
    bool pending_ = false;
};

// IRQs wake the UI immediately; active contacts retain a bounded polling
// fallback. Idle controllers need only a health read, and NACKs back off.
class TouchSchedule {
public:
    void Request() { requested_ = true; }
    bool Due(uint32_t now, bool active, bool asserted, bool irq_observed = true) const {
        const uint32_t elapsed = now - attempted_;
        if (retry_ms_) return requested_ && elapsed >= retry_ms_;
        return elapsed >= (requested_ ? 5u : active || asserted || !irq_observed ? 16u : 500u);
    }
    void Begin(uint32_t now) { attempted_ = now; requested_ = false; }
    void Complete(TouchRead result) {
        awaiting_coordinates_ = result == TouchRead::AwaitingCoordinates;
        if (awaiting_coordinates_) Request(); // poll again in 5 ms, without a false release
        if (result != TouchRead::Error) { retry_ms_ = 0; return; }
        requested_ = true;
        retry_ms_ = retry_ms_ ? (retry_ms_ < 80 ? retry_ms_ * 2 : 160) : 10;
    }
    bool AwaitingCoordinates() const { return awaiting_coordinates_; }
private:
    uint32_t attempted_ = 0;
    uint16_t retry_ms_ = 0;
    bool requested_ = true;
    bool awaiting_coordinates_ = false;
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
        const uint16_t x = uint16_t((p[0] & 0x3f) << 8 | p[1]);
        const uint16_t y = uint16_t(p[2] << 8 | p[3]);
        if (x >= width || y >= height) return false;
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
} // namespace espp4_a

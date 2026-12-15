// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "doit_s31_config.h"
#include <array>
#include <cstdint>
#include <span>

namespace doit_s31 {
constexpr unsigned kTouchPointers = 10;
constexpr uint32_t kTouchBusHz = 400000;
constexpr size_t kTouchReportBytes = 5 + kTouchPointers * 7;
constexpr uint16_t kTouchReportRegister = 0x10;

struct TouchWindow {
    uint32_t start_us, end_us, transfer_us;

    constexpr bool Allows(uint32_t age) const {
        return start_us && age >= start_us && age <= end_us && transfer_us <= end_us - age;
    }
};

constexpr uint32_t TouchReadTimeUs(size_t bytes) {
    // Include both address phases, ACK bits, register bytes and API overhead.
    return ((bytes + 4) * 9 * 1000000 + kTouchBusHz - 1) / kTouchBusHz + 250;
}

constexpr uint32_t TouchReceiveTimeUs(size_t bytes) {
    return ((bytes + 1) * 9 * 1000000 + kTouchBusHz - 1) / kTouchBusHz + 125;
}

constexpr TouchWindow TouchBlankWindow(uint32_t period_us, uint32_t transfer_us) {
    constexpr uint32_t start_guard_us = 200;
    constexpr uint32_t end_guard_us = 150;
    const uint32_t blank_us = period_us * DOIT_S31_LCD_VFP / DOIT_S31_LCD_TOTAL_LINES;
    // Start 900 us into VFP as in the reference for typical packets. Larger
    // reports can start earlier, reserving at least 200 us at the beginning.
    if (blank_us < start_guard_us + end_guard_us) return {};
    const uint32_t remaining_us = blank_us - start_guard_us - end_guard_us;
    if (transfer_us > remaining_us) return {};
    const uint32_t extra_us = remaining_us - transfer_us;
    // Leave up to 150 us of scheduling slack without shortening the guards.
    const uint32_t lead = extra_us < 150 ? start_guard_us : start_guard_us + extra_us - 150;
    return {period_us - blank_us + (lead < 900 ? lead : 900), period_us - end_guard_us, transfer_us};
}

constexpr uint32_t TouchFramePeriodUs(uint32_t measured_us) {
    constexpr uint32_t guard_us = 1000;
    // A delayed interrupt can change the measured interval without changing
    // the LCD clock. Discard gaps and predict VFP from the selected timing.
    return measured_us >= DOIT_S31_LCD_PERIOD_US - guard_us &&
           measured_us <= DOIT_S31_LCD_PERIOD_US + guard_us ? DOIT_S31_LCD_PERIOD_US : 0;
}

struct TouchContact {
    uint16_t x = 0, y = 0;
    bool pressed = false;
};
using TouchReport = std::array<TouchContact, kTouchPointers>;

constexpr bool SameContacts(const TouchReport& first, const TouchReport& second) {
    for (size_t i = 0; i < first.size(); ++i) {
        if (first[i].pressed != second[i].pressed) return false;
    }
    return true;
}

// ST7102 TDDI Interface Protocol V01.01, report-page registers. Register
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
        const uint16_t y = uint16_t((p[2] & 0x3f) << 8 | p[3]);
        if (x >= width || y >= height) return false;
        next[i] = {x, y, true};
    }
    report = next;
    return true;
}

constexpr uint8_t TouchChecksum(std::span<const uint8_t> bytes) {
    uint8_t checksum = 0x5a;
    for (const uint8_t byte : bytes) {
        checksum = uint8_t(checksum + byte);
        checksum = uint8_t((checksum << 1) | (checksum >> 7));
    }
    return checksum;
}

// Read the complete latched report and publish only valid coordinate events.
template<class Read>
bool ReadTouch(Read read, unsigned slots, uint16_t width, uint16_t height,
               TouchReport& report) {
    if (!slots || slots > kTouchPointers) return false;
    // The reporting table is latched until the last supported slot is read.
    // Fetch its four-byte header, fixed slots and trailing checksum together.
    std::array<uint8_t, kTouchReportBytes> bytes;
    bytes.fill(0xff);
    const size_t payload = 4 + slots * 7;
    if (!read(kTouchReportRegister, bytes.data(), payload + 1)) return false;
    const uint8_t status = bytes[0];
    if (status & (0x80 | 0x04)) return false; // Shared reset request or unsupported proximity payload.
    const bool coordinates = (status & 8) != 0;
    if (TouchChecksum({bytes.data(), coordinates ? payload : 4}) != bytes[payload]) return false;
    // A proximity/gesture event (or no new IRQ) is not a finger release.
    // Only a coordinate report with all slots invalid releases the contacts.
    if (!coordinates) return true;
    return DecodeTouch(std::span<const uint8_t>(bytes.data() + 4, slots * 7), width, height, report);
}
} // namespace doit_s31

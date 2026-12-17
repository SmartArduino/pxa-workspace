// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "doit_s31_config.h"
#include <array>
#include <cstdint>
#include <span>

namespace doit_s31 {
constexpr unsigned kTouchPointers = 10;
// 375 kHz 只用于触摸。降至 300 kHz 曾在 60 Hz 下超窗，改速率时
// 要用真实时钟与完整报告长度复算窗口，同时验证 5 点和 10 点两种配置。
constexpr uint32_t kTouchBusHz = 375000;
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
    // Reserve both guards even for the 75-byte ten-slot report.
    if (blank_us < start_guard_us + end_guard_us) return {};
    const uint32_t remaining_us = blank_us - start_guard_us - end_guard_us;
    if (transfer_us > remaining_us) return {};
    const uint32_t extra_us = remaining_us - transfer_us;
    // Leave up to 150 us of scheduling slack without shortening the guards.
    const uint32_t lead = extra_us < 150 ? start_guard_us : start_guard_us + extra_us - 150;
    // Start the normal five-slot burst early to leave room for a retry.
    const uint32_t limit = transfer_us == TouchReadTimeUs(40) ? 400 : 900;
    return {period_us - blank_us + (lead < limit ? lead : limit), period_us - end_guard_us, transfer_us};
}

constexpr uint32_t TouchFramePeriodUs(uint32_t measured_us) {
    constexpr uint32_t guard_us = 1000;
    // A delayed interrupt can change the measured interval without changing
    // the LCD clock. Discard gaps and predict VFP from the selected timing.
    return measured_us >= DOIT_S31_LCD_PERIOD_US - guard_us &&
           measured_us <= DOIT_S31_LCD_PERIOD_US + guard_us ? DOIT_S31_LCD_PERIOD_US : 0;
}

constexpr bool DeferForTouch(uint32_t period, uint32_t age) {
    // Allow 1 ms for a control transaction already in flight. A stale VSYNC
    // must not prevent other devices from making progress.
    const uint32_t blank = period * DOIT_S31_LCD_VFP / DOIT_S31_LCD_TOTAL_LINES;
    return period && age <= period + 1000 && age + blank + 1000 >= period;
}

// 调用前须验证身份。每次读数均须确认 Normal，读取失败不能等同于计数为零。
// 使用有符号返回值保留全部 16 位合法计数，负值表示读失败。
template<class ReadScan, class Delay>
bool ConfirmZeroScan(ReadScan read_scan, Delay delay_ms) {
    if (read_scan() != 0) return false;
    delay_ms(100);
    if (read_scan() != 0) return false;
    delay_ms(180);
    return read_scan() == 0;
}

enum class TouchResult { Coordinates, Other, Transfer, Checksum, AllOnes, Invalid };

constexpr bool CanRetry(TouchResult result, bool pending, int32_t remaining, size_t size) {
    return pending && remaining >= int32_t(TouchReadTimeUs(size) + 50) &&
           (result == TouchResult::Transfer || result == TouchResult::Checksum ||
            result == TouchResult::AllOnes);
}

// 复用的是触摸芯片内部的寄存器地址。任何其他触摸寄存器访问都必须
// Invalidate()。连续两次复用失败后，本次运行固定回到完整寻址。
class ReportSelection {
public:
    bool Reuse(int64_t now) const {
        return selected_ && now - selected_ < 100000 && failures_ < 2;
    }
    void Invalidate() { selected_ = 0; }
    void Complete(bool reused, TouchResult first, TouchResult last, int64_t now) {
        if (reused) failures_ = first == TouchResult::Coordinates ? 0 : failures_ + 1;
        selected_ = last == TouchResult::Coordinates ? now : 0;
    }
private:
    int64_t selected_ = 0;
    unsigned failures_ = 0;
};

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
TouchResult ReadTouch(Read read, unsigned slots, uint16_t width, uint16_t height,
                      TouchReport& report) {
    if (!slots || slots > kTouchPointers) return TouchResult::Invalid;
    // 5 点包必须一次收满 40 字节。实测拆成 32+8 时 INT 可能提前释放，
    // 尾部不再属于同一份报告。不要按当前手指数缩短固定槽位或跳过校验。
    std::array<uint8_t, kTouchReportBytes> bytes;
    bytes.fill(0xff);
    const size_t payload = 4 + slots * 7;
    if (!read(kTouchReportRegister, bytes.data(), payload + 1)) return TouchResult::Transfer;
    if (bytes[0] == 0xff) {
        for (size_t i = 1; i <= payload; ++i) if (bytes[i] != 0xff) return TouchResult::Invalid;
        return TouchResult::AllOnes;
    }
    const uint8_t status = bytes[0];
    if (status & (0x80 | 0x04)) return TouchResult::Invalid; // Shared reset request or unsupported proximity payload.
    const bool coordinates = (status & 8) != 0;
    if (TouchChecksum({bytes.data(), coordinates ? payload : 4}) != bytes[payload]) return TouchResult::Checksum;
    // A proximity/gesture event (or no new IRQ) is not a finger release.
    // Only a coordinate report with all slots invalid releases the contacts.
    if (!coordinates) return TouchResult::Other;
    return DecodeTouch(std::span<const uint8_t>(bytes.data() + 4, slots * 7), width, height, report)
        ? TouchResult::Coordinates : TouchResult::Invalid;
}
} // namespace doit_s31

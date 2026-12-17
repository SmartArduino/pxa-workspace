// SPDX-License-Identifier: Apache-2.0
#include "doit_s31_touch.h"
#include <pxadb_pointer_samples.h>
#include <algorithm>
#include <cassert>
#include <cstdio>

int main() {
    using doit_s31::TouchResult;
    static_assert(DOIT_S31_LCD_TOTAL_LINES == 1024 && DOIT_S31_LCD_LINE_CLOCKS == 565);
    static_assert(DOIT_S31_LCD_VSYNC == 5 && DOIT_S31_LCD_VBP == 6 && DOIT_S31_LCD_VFP == 159);
    constexpr uint32_t period_us = DOIT_S31_LCD_PERIOD_US;
    static_assert(doit_s31::TouchFramePeriodUs(period_us + 500) == period_us);
    static_assert(doit_s31::TouchFramePeriodUs(period_us - 500) == period_us);
    static_assert(!doit_s31::TouchFramePeriodUs(2 * period_us));
    constexpr auto five_us = doit_s31::TouchReadTimeUs(40);
    constexpr auto ten_us = doit_s31::TouchReadTimeUs(75);
    constexpr auto five_points = doit_s31::TouchBlankWindow(period_us, five_us);
    constexpr auto ten_points = doit_s31::TouchBlankWindow(period_us, ten_us);
    static_assert(five_points.Allows(five_points.start_us));
    static_assert(ten_points.Allows(ten_points.start_us));
    static_assert(ten_points.Allows(ten_points.end_us - ten_us));
    static_assert(!ten_points.Allows(ten_points.end_us - ten_us + 1));
    constexpr auto blank = period_us * DOIT_S31_LCD_VFP / DOIT_S31_LCD_TOTAL_LINES;
    constexpr auto start = period_us - blank;
    static_assert(five_us == 1306 && doit_s31::TouchReceiveTimeUs(40) == 1109);
    static_assert(five_points.start_us == start + 400);
    static_assert(ten_points.start_us >= start + 200 && ten_points.end_us == period_us - 150);
    static_assert(!doit_s31::DeferForTouch(period_us, start - 1001));
    static_assert(doit_s31::DeferForTouch(period_us, start - 1000));
    static_assert(doit_s31::DeferForTouch(period_us, period_us));
    static_assert(!doit_s31::DeferForTouch(period_us, period_us + 1001));
    static_assert(!doit_s31::DeferForTouch(0, 0));
    static_assert(doit_s31::CanRetry(TouchResult::Checksum, true, five_us + 50, 40));
    static_assert(!doit_s31::CanRetry(TouchResult::Checksum, false, five_us + 50, 40));
    static_assert(!doit_s31::CanRetry(TouchResult::Transfer, true, five_us + 49, 40));
    static_assert(!doit_s31::CanRetry(TouchResult::Transfer, true, -1, 40));
    static_assert(doit_s31::CanRetry(TouchResult::AllOnes, true, five_us + 50, 40));
    static_assert(!doit_s31::CanRetry(TouchResult::Invalid, true, five_us + 50, 40));
    const auto check_scan = [](std::array<int, 3> samples, unsigned expected_reads) {
        unsigned i = 0, elapsed = 0;
        const bool reset = doit_s31::ConfirmZeroScan([&] { return samples.at(i++); },
                                                     [&](unsigned ms) { elapsed += ms; });
        assert(i == expected_reads);
        assert(elapsed == (i == 3 ? 280u : i == 2 ? 100u : 0u));
        return reset;
    };
    assert(check_scan({0, 0, 0}, 3));
    assert(!check_scan({-1, 0, 0}, 1));
    assert(!check_scan({0, -1, 0}, 2));
    assert(!check_scan({0, 0, -1}, 3));
    assert(!check_scan({0, 0, 1}, 3));
    assert(!check_scan({0xffff, 0, 0}, 1));
    doit_s31::ReportSelection selection;
    assert(!selection.Reuse(100));
    selection.Complete(false, TouchResult::Coordinates, TouchResult::Coordinates, 100);
    assert(selection.Reuse(100099) && !selection.Reuse(100100));
    selection.Invalidate();
    assert(!selection.Reuse(100101));
    selection.Complete(false, TouchResult::Coordinates, TouchResult::Coordinates, 110000);
    selection.Complete(true, TouchResult::Checksum, TouchResult::Coordinates, 130000);
    assert(selection.Reuse(150000));
    selection.Complete(true, TouchResult::Transfer, TouchResult::Coordinates, 150000);
    assert(!selection.Reuse(170000));
    selection.Complete(false, TouchResult::Coordinates, TouchResult::Coordinates, 170000);
    assert(!selection.Reuse(190000));
    static_assert(!five_points.Allows(five_points.start_us - 1));
    static_assert(five_points.Allows(five_points.start_us + 150));
    static_assert(!doit_s31::TouchBlankWindow(0, ten_us).start_us);
#if PXA_DOIT_S31_PANEL_LONG_VFP
    static_assert(period_us == 20089);
#else
    static_assert(period_us == 16667);
#endif
    constexpr uint8_t zero_header[4]{};
    static_assert(doit_s31::TouchChecksum(zero_header) == 0xa5);

    std::array<uint8_t, 35> bytes{};
    auto finger = [&](unsigned slot, uint16_t x, uint16_t y, bool down) {
        auto* p = bytes.data() + slot * 7;
        p[0] = uint8_t((down ? 0x80 : 0) | 0x40 | (x >> 8));
        p[1] = uint8_t(x); p[2] = uint8_t(y >> 8); p[3] = uint8_t(y);
    };
    doit_s31::TouchReport report{};
    for (unsigned i = 0; i < 5; ++i) finger(i, 20 + i * 100, 40 + i * 190, true);
    assert(doit_s31::DecodeTouch(bytes, 480, 854, report));
    for (unsigned i = 0; i < 5; ++i)
        assert(report[i].pressed && report[i].x == 20 + i * 100 && report[i].y == 40 + i * 190);
    const auto all_pressed = report;
    // Lifting the first finger must not transfer the other fingers to slot 0.
    finger(0, 20, 40, false);
    assert(doit_s31::DecodeTouch(bytes, 480, 854, report));
    assert(!report[0].pressed && report[1].pressed && report[1].x == 120);
    assert(!doit_s31::SameContacts(all_pressed, report));
    const auto after_lift = report;
    // Crossing coordinates keeps controller identity, rather than nearest XY.
    finger(1, 420, 800, true); finger(4, 120, 230, true);
    assert(doit_s31::DecodeTouch(bytes, 480, 854, report));
    assert(doit_s31::SameContacts(after_lift, report));
    assert(report[1].x == 420 && report[4].x == 120);
    finger(2, 479, 853, true);
    assert(doit_s31::DecodeTouch(bytes, 480, 854, report));
    auto previous = report;
    finger(2, 480, 853, true);
    assert(!doit_s31::DecodeTouch(bytes, 480, 854, report));
    assert(report[2].x == previous[2].x && report[4].pressed);
    assert(!doit_s31::DecodeTouch(std::span<const uint8_t>(bytes.data(), 34), 480, 854, report));
    std::array<uint8_t, 77> oversized{};
    assert(!doit_s31::DecodeTouch(oversized, 480, 854, report));
    finger(2, 200, 300, true);
    unsigned reads = 0;
    auto read = [&](int reg, uint8_t* output, size_t n) {
        ++reads;
        assert(reg == 0x10 && n == 40);
        std::fill_n(output, n, uint8_t(0));
        *output = 8;
        std::copy(bytes.begin(), bytes.end(), output + 4);
        output[n - 1] = doit_s31::TouchChecksum({output, n - 1});
        return true;
    };
    assert(doit_s31::ReadTouch(read, 5, 480, 854, report) == TouchResult::Coordinates && reads == 1);
    // I2C failure preserves the snapshot for the board's bounded grace period.
    assert(doit_s31::ReadTouch([](int, uint8_t*, size_t) { return false; }, 5, 480, 854, report) == TouchResult::Transfer);
    assert(report[1].pressed && report[4].pressed);
    assert(doit_s31::ReadTouch([](int reg, uint8_t* p, size_t n) {
        assert(reg == 0x10 && n == 40);
        std::fill_n(p, n, uint8_t(0));
        p[n - 1] = 0xa5;
        return true;
    }, 5, 480, 854, report) == TouchResult::Other);
    assert(report[1].pressed && report[4].pressed);
    assert(doit_s31::ReadTouch([&](int reg, uint8_t* p, size_t n) {
        read(reg, p, n);
        p[5] ^= 1;
        return true;
    }, 5, 480, 854, report) == TouchResult::Checksum);
    assert(report[1].x == 420 && report[4].pressed);
    assert(doit_s31::ReadTouch([](int reg, uint8_t* p, size_t n) {
        assert(reg == 0x10 && n == 40); *p = 0x88; return true;
    }, 5, 480, 854, report) == TouchResult::Invalid);
    assert(report[1].pressed && report[4].pressed);
    for (unsigned i = 0; i < 5; ++i) finger(i, 0, 0, false);
    assert(doit_s31::ReadTouch(read, 5, 480, 854, report) == TouchResult::Coordinates);
    for (const auto& p : report) assert(!p.pressed);
    std::array<uint8_t, 70> ten{};
    for (unsigned i = 0; i < 10; ++i) {
        ten[i*7] = 0x81; ten[i*7+1] = 0xdf; // x=479
        ten[i*7+2] = 0xc3; ten[i*7+3] = 0x55; // y=853
    }
    assert(doit_s31::DecodeTouch(ten, 480, 854, report));
    for (const auto& p : report) assert(p.pressed && p.x == 479 && p.y == 853);
    assert(doit_s31::ReadTouch([&](int reg, uint8_t* output, size_t n) {
        assert(reg == 0x10 && n == 75);
        std::fill_n(output, n, uint8_t(0xff));
        output[0] = 8;
        std::copy(ten.begin(), ten.end(), output + 4);
        output[n - 1] = doit_s31::TouchChecksum({output, n - 1});
        return true;
    }, 10, 480, 854, report) == TouchResult::Coordinates);
    for (const auto& p : report) assert(p.pressed && p.x == 479 && p.y == 853);
    assert(doit_s31::ReadTouch(read, 11, 480, 854, report) == TouchResult::Invalid);
    assert(doit_s31::ReadTouch([](int, uint8_t* data, size_t n) {
        std::fill_n(data, n, uint8_t(0xff));
        return true;
    }, 5, 480, 854, report) == TouchResult::AllOnes);
    assert(report[9].pressed && report[9].y == 853);
    pxadb::PointerSamples<5> samples;
    for (unsigned i = 0; i < 5; ++i) assert(samples.Push(i, i * 50, 600, true));
    for (unsigned i = 0; i < 5; ++i) {
        bool more;
        assert(samples.Read(i, more).pressed && !more);
    }
    assert(samples.Push(0, 0, 600, false));
    for (unsigned i = 1; i < 5; ++i) {
        bool more; assert(samples.Read(i, more).pressed);
    }
    for (unsigned i = 0; i < 5; ++i) {
        assert(samples.Cancel(i)); assert(samples.Push(i, 200, 500, true));
        bool more;
        const auto cancelled = samples.Read(i, more);
        assert(cancelled.cancel && !cancelled.pressed && more);
        assert(samples.Read(i, more).pressed && !more);
    }
    assert(!samples.Push(5, 0, 0, true));
    puts("DOIT-S31: ten fixed touch IDs, crossing/lifting, malformed reports, I2C errors and independent cancellation passed");
}

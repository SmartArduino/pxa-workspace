// SPDX-License-Identifier: Apache-2.0
#include "espp4_a_touch.h"
#include <pxadb_pointer_samples.h>
#include <algorithm>
#include <cassert>
#include <cstdio>

static void TestPanelProbe() {
    uint16_t chip = 0x9084;
    const auto read_id = [](void* context) { return *static_cast<uint16_t*>(context); };
    const uint8_t landscape[] = {0x91, 0x65, 0};
    const uint8_t shared[] = {0x93, 0x65, 0x24};
    const uint8_t rx050t[] = {0x90, 0x84, 0x00};
    const uint8_t rx101q[] = {0x93, 0x86, 0x00};
    const uint8_t unknown[] = {0xff, 0xff, 0xff};
    assert(espp4_a_match_panel(rx050t, nullptr, nullptr) == ESPP4_RX050T);
    assert(espp4_a_match_panel(rx101q, nullptr, nullptr) == ESPP4_RX101Q);
    assert(espp4_a_match_panel(landscape, read_id, &chip) == ESPP4_JD9165T);
    assert(espp4_a_match_panel(shared, read_id, &chip) == ESPP4_RX050T);
    assert(espp4_a_match_panel(unknown, read_id, &chip) == ESPP4_RX050T);
    chip = 0x9386;
    assert(espp4_a_match_panel(nullptr, read_id, &chip) == ESPP4_RX101Q);
    assert(espp4_a_match_panel(shared, read_id, &chip) == ESPP4_RX101Q);
    chip = 0;
    assert(espp4_a_match_panel(shared, read_id, &chip) == ESPP4_JD9365DA);
    assert(espp4_a_match_panel(unknown, read_id, &chip) == ESPP4_ST7102);
    assert(espp4_a_match_panel(nullptr, nullptr, nullptr) == ESPP4_ST7102);
}

static void TestRxTouch() {
    using namespace espp4_a;
    // First active reports from the supplier's RX050T and RX101Q captures.
    std::array<uint8_t, kJadardReportBytes> bytes{};
    bytes.fill(0xff);
    TouchReport report{};
    const uint8_t small[] = {1, 0, 0xff, 0x01, 0x50, 0x02, 0x8e, 0x44};
    const uint8_t large[] = {1, 0x10, 0xff, 0x01, 0xb3, 0x03, 0x1e, 0x39};
    assert((RxReportCommand(ESPP4_RX050T) == std::array<uint8_t, 6>{0xf3, 0x20, 1, 0x11, 0x20, 1}));
    assert((RxReportCommand(ESPP4_RX101Q) == std::array<uint8_t, 6>{0xf3, 0x20, 2, 0x11, 0x20, 1}));
    std::copy(std::begin(small), std::end(small), bytes.begin());
    std::fill_n(bytes.data() + 8, 4, 0x7f); // Undefined slots after the last contact.
    assert(DecodeJadardTouch(bytes, 720, 1280, report, ESPP4_RX050T));
    assert(report[0].pressed && report[0].x == 336 && report[0].y == 654);
    std::copy(std::begin(large), std::end(large), bytes.begin());
    assert(DecodeJadardTouch(bytes, 800, 1280, report, ESPP4_RX101Q));
    assert(report[0].pressed && report[0].x == 435 && report[0].y == 798);
    bytes[3] = 0x02; bytes[4] = 0xd0;
    assert(!DecodeJadardTouch(bytes, 720, 1280, report, ESPP4_RX050T));
    assert(report[0].x == 435 && report[0].y == 798);
    unsigned reads = 0;
    assert(ReadRxTouch([&](const auto& cmd, auto& data) {
        assert(cmd == RxReportCommand(ESPP4_RX050T));
        data = bytes;
        if (++reads == 2) std::copy(std::begin(small), std::end(small), data.begin());
        return true;
    }, ESPP4_RX050T, 720, 1280, report) == TouchRead::Ready);
    assert(reads == 2 && report[0].pressed && report[0].x == 336);
    reads = 0;
    assert(ReadRxTouch([&](const auto&, auto& data) {
        ++reads;
        data = bytes;
        return true;
    }, ESPP4_RX050T, 720, 1280, report) == TouchRead::Error);
    assert(reads == 2 && report[0].pressed && report[0].x == 336);
    reads = 0;
    assert(ReadRxTouch([&](const auto&, auto&) { ++reads; return false; },
                        ESPP4_RX050T, 720, 1280, report) == TouchRead::Error);
    assert(reads == 1 && report[0].pressed);
    // RX050T on the cover glass: count is already one but no slot has
    // coordinates. Retain the previous state until we get a real report.
    bytes.fill(0xff);
    bytes[0] = 1; bytes[1] = 0; bytes[7] = 0;
    reads = 0;
    auto receive = [&](const auto&, auto& data) { ++reads; data = bytes; return true; };
    assert(ReadRxTouch(receive, ESPP4_RX050T, 720, 1280, report) == TouchRead::AwaitingCoordinates);
    assert(reads == 1 && report[0].pressed && report[0].x == 336);
    assert(ReadRxTouch(receive, ESPP4_RX101Q, 800, 1280, report) == TouchRead::Error);
    std::copy_n(small + 3, 5, bytes.data() + 8);
    assert(ReadRxTouch(receive, ESPP4_RX050T, 720, 1280, report) == TouchRead::Ready);
    assert(!report[0].pressed && report[1].pressed && report[1].x == 336);
    bytes[0] = 0;
    assert(DecodeJadardTouch(bytes, 800, 1280, report, ESPP4_RX101Q) && !report[0].pressed);
}

static void TestCoverGlassPull() {
    using espp4_a::TouchContact;
    const TouchContact first{360, 88, true};
    const TouchContact down{365, 123, true};
    const TouchContact across{420, 91, true};
    espp4_a::RxTopPull pull;
    pxadb::PointerSamples<5> queue;
    bool more;
    auto begin = [&] {
        queue.Clear();
        assert(pull.Push(queue, 2, first, {}, 100, true, true, 300));
        assert(!queue.active());
    };
    begin();
    assert(pull.Push(queue, 2, down, first, 120, true, false, 300));
    const auto start = queue.Read(2, more);
    assert(start.pressed && start.x == first.x && start.y == 1 && more);
    assert(queue.Read(2, more).y == down.y && !more);

    // Taps, horizontal moves, a held press and a second finger stay in the app.
    begin();
    assert(pull.Push(queue, 2, {}, first, 118, false, false, 300));
    assert(queue.Read(2, more).y == first.y && more);
    assert(!queue.Read(2, more).pressed && !more);
    begin();
    assert(pull.Push(queue, 2, across, first, 116, true, false, 300));
    assert(queue.Read(2, more).y == first.y && more);
    begin();
    assert(pull.Push(queue, 2, down, first, 165, true, false, 300));
    assert(queue.Read(2, more).y == first.y && more);
    begin();
    assert(pull.Push(queue, 2, down, first, 116, false, false, 300));
    assert(queue.Read(2, more).y == first.y && more);
    begin();
    pull.Cancel();
    assert(pull.Push(queue, 2, down, {}, 200, true, true, 300));
    assert(queue.Read(2, more).y == down.y && !more);

    // Captured RX050T swipe: after a series of positionless reports the
    // first real coordinate was y=288. Only a cover entry can claim it.
    const TouchContact late{239, 288, true}, next{252, 343, true};
    auto late_start = [&](TouchContact second, bool cover, bool single, unsigned dt) {
        queue.Clear();
        assert(pull.Push(queue, 0, late, {}, 10, true, true, 300, cover));
        assert(pull.Push(queue, 0, second, late, 10 + dt, single, false, 300));
        return queue.Read(0, more).y;
    };
    assert(late_start(next, true, true, 17) == 1);
    assert(late_start(next, false, true, 17) == late.y);
    assert(late_start(next, true, false, 17) == late.y);
    assert(late_start(next, true, true, 90) == late.y);
    assert(late_start({}, true, false, 17) == late.y);
    assert(late_start({300, 320, true}, true, true, 17) == late.y);
    assert(late_start({230, 245, true}, true, true, 17) == late.y);
    queue.Clear();
    assert(pull.Push(queue, 0, {240, 301, true}, {}, 100, true, true, 300, true));
    assert(queue.Read(0, more).y == 301 && !more);
}

int main() {
    TestCoverGlassPull();
    TestPanelProbe();
    TestRxTouch();
    {
        using espp4_a::TouchRead;
        espp4_a::TouchSchedule schedule;
        // Waiting on the bezel must not trigger the 10/20/40/80 ms bus backoff.
        for (unsigned now = 10; now < 200; now += 5) {
            assert(schedule.Due(now, false, false));
            schedule.Begin(now);
            schedule.Complete(TouchRead::AwaitingCoordinates);
            assert(schedule.AwaitingCoordinates() && !schedule.Due(now + 4, false, false));
        }
        schedule.Begin(200); schedule.Complete(TouchRead::Ready);
        assert(!schedule.AwaitingCoordinates() && !schedule.Due(205, false, false));
        assert(schedule.Due(1000, false, false));
        schedule.Begin(1000); schedule.Complete(TouchRead::Ready);
        assert(!schedule.Due(1499, false, false));
        assert(schedule.Due(1016, false, false, false)); // Poll until IRQ wiring proves active.
        assert(schedule.Due(1500, false, false));
        assert(!schedule.Due(1015, true, false));
        assert(schedule.Due(1016, true, false));
        assert(schedule.Due(1016, false, true));
        schedule.Request(); assert(schedule.Due(1005, false, false));
        schedule.Begin(1005);
        schedule.Request(); // A second IRQ during a read must survive it.
        schedule.Complete(TouchRead::Ready); assert(schedule.Due(1010, false, false));
        schedule.Begin(1010); schedule.Complete(TouchRead::Error);
        assert(!schedule.Due(1019, true, true));
        assert(schedule.Due(1020, false, false));
        schedule.Begin(1020); schedule.Complete(TouchRead::Error);
        assert(!schedule.Due(1039, true, true) && schedule.Due(1040, true, true));
        for (unsigned i=0;i<10;++i) {schedule.Begin(2000);schedule.Complete(TouchRead::Error);}
        assert(!schedule.Due(2159, true, true) && schedule.Due(2160, false, false));
        schedule.Begin(UINT32_MAX-4); schedule.Complete(TouchRead::Ready);
        schedule.Request(); assert(schedule.Due(0, false, false));
        assert(!schedule.AwaitingCoordinates());
    }
    std::array<uint8_t, 35> bytes{};
    auto finger = [&](unsigned slot, uint16_t x, uint16_t y, bool down) {
        auto* p = bytes.data() + slot * 7;
        p[0] = uint8_t((down ? 0x80 : 0) | 0x40 | (x >> 8));
        p[1] = uint8_t(x); p[2] = uint8_t(y >> 8); p[3] = uint8_t(y);
    };
    espp4_a::TouchReport report{};
    for (unsigned i = 0; i < 5; ++i) finger(i, 20 + i * 100, 40 + i * 190, true);
    assert(espp4_a::DecodeTouch(bytes, 480, 854, report));
    for (unsigned i = 0; i < 5; ++i)
        assert(report[i].pressed && report[i].x == 20 + i * 100 && report[i].y == 40 + i * 190);
    // Lifting the first finger must not transfer the other fingers to slot 0.
    finger(0, 20, 40, false);
    assert(espp4_a::DecodeTouch(bytes, 480, 854, report));
    assert(!report[0].pressed && report[1].pressed && report[1].x == 120);
    // Crossing coordinates keeps controller identity, rather than nearest XY.
    finger(1, 420, 800, true); finger(4, 120, 230, true);
    assert(espp4_a::DecodeTouch(bytes, 480, 854, report));
    assert(report[1].x == 420 && report[4].x == 120);
    finger(2, 479, 853, true);
    assert(espp4_a::DecodeTouch(bytes, 480, 854, report));
    auto previous = report;
    finger(2, 480, 853, true);
    assert(!espp4_a::DecodeTouch(bytes, 480, 854, report));
    assert(report[2].x == previous[2].x && report[4].pressed);
    assert(!espp4_a::DecodeTouch(std::span<const uint8_t>(bytes.data(), 34), 480, 854, report));
    std::array<uint8_t, 42> oversized{};
    assert(!espp4_a::DecodeTouch(oversized, 480, 854, report));
    finger(2, 200, 300, true);
    unsigned reads = 0;
    auto read = [&](int reg, uint8_t* output, size_t n) {
        ++reads;
        if (reg == 0x10) { assert(n == 1); *output = 8; }
        else { assert(reg == 0x14 && n == 35); std::copy(bytes.begin(), bytes.end(), output); }
        return true;
    };
    assert(espp4_a::ReadTouch(read, 5, 480, 854, report) && reads == 2);
    // I2C failure preserves the snapshot for the board's bounded grace period.
    assert(!espp4_a::ReadTouch([](int, uint8_t*, size_t) { return false; }, 5, 480, 854, report));
    assert(report[1].pressed && report[4].pressed);
    assert(espp4_a::ReadTouch([](int reg, uint8_t* p, size_t n) {
        assert(reg == 0x10 && n == 1); *p = 0; return true;
    }, 5, 480, 854, report));
    for (const auto& p : report) assert(!p.pressed);
    std::array<uint8_t, espp4_a::kJadardReportBytes> jadard;
    jadard.fill(0xff);
    // The vendor's trace begins 01 00 FF 01 29 00 4C for one contact.
    const uint8_t captured[] = {0x01, 0x00, 0xff, 0x01, 0x29, 0x00, 0x4c, 0xff};
    std::copy(std::begin(captured), std::end(captured), jadard.begin());
    assert(espp4_a::DecodeJadardTouch(jadard, 1024, 600, report));
    assert(report[0].pressed && report[0].x == 76 && report[0].y == 297);
    // A physical press near the display's upper-right corner reports X=40, Y=985.
    jadard[3] = 0x00; jadard[4] = 0x28;
    jadard[5] = 0x03; jadard[6] = 0xd9;
    assert(espp4_a::DecodeJadardTouch(jadard, 1024, 600, report));
    assert(report[0].pressed && report[0].x == 985 && report[0].y == 40);
    auto* fifth = jadard.data() + 3 + 4 * 5;
    const uint8_t corner[] = {0x02, 0x57, 0x03, 0xff, 0x01};
    std::copy(std::begin(corner), std::end(corner), fifth);
    jadard[0] = 2;
    assert(espp4_a::DecodeJadardTouch(jadard, 1024, 600, report));
    assert(report[0].pressed && report[4].pressed);
    std::fill_n(jadard.data() + 3, 5, 0xff);
    jadard[0] = 1;
    assert(espp4_a::DecodeJadardTouch(jadard, 1024, 600, report));
    assert(!report[0].pressed && report[4].pressed && report[4].x == 1023 && report[4].y == 599);
    fifth[1] = 0x58;
    assert(!espp4_a::DecodeJadardTouch(jadard, 1024, 600, report));
    assert(report[4].pressed && report[4].x == 1023);
    fifth[1] = 0x57;
    fifth[2] = 0x04;
    assert(!espp4_a::DecodeJadardTouch(jadard, 1024, 600, report));
    jadard[0] = 0;
    assert(espp4_a::DecodeJadardTouch(jadard, 1024, 600, report));
    for (const auto& p : report) assert(!p.pressed);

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
    puts("ESPP4-A: five fixed touch IDs, crossing/lifting, malformed reports, I2C errors and independent cancellation passed");
}

// SPDX-License-Identifier: Apache-2.0
#include "doit_s31_scanout.h"
#include <cassert>
#include <cstdio>

int main() {
    doit_s31::ScanoutClock clock;
    uint64_t time = 0;
    const auto first = clock.Fence();
    assert(!clock.Timestamp(first, 100, time));
    clock.Complete(100);
    assert(!clock.Timestamp(first, 150, time)); // Latched, not fully scanned.
    const auto second = clock.Fence();
    clock.Complete(200);
    assert(clock.Timestamp(first, 250, time) && time == 200);
    assert(!clock.Timestamp(second, 250, time));
    clock.Complete(300);
    assert(clock.Timestamp(second, 350, time) && time == 300);
    // Late collection retains the actual VSYNC, not the task wake-up time.
    assert(clock.Timestamp(first, 1000, time) && time == 200);
    for (unsigned i = 4; i <= 70; ++i) clock.Complete(i * 100);
    assert(clock.Timestamp(first, 8000, time) && time == 7000);
    // VSYNC event counter and ISR microsecond timestamp wrap independently.
    doit_s31::ScanoutClock wrap(UINT32_MAX - 1);
    const auto fence = wrap.Fence();
    wrap.Complete(UINT32_MAX - 10);
    assert(!wrap.Timestamp(fence, UINT64_C(0x100000020), time));
    wrap.Complete(16);
    assert(wrap.Timestamp(fence, UINT64_C(0x100000020), time) && time == UINT64_C(0x100000010));
    const auto next = wrap.Fence();
    wrap.Complete(32); wrap.Complete(48);
    assert(wrap.Timestamp(next, UINT64_C(0x100000040), time) && time == UINT64_C(0x100000030));
    doit_s31::ScanoutClock timing;
    timing.Complete(UINT32_MAX - 10000);
    timing.Complete(6500);
    timing.Complete(41500);
    const auto stats = timing.TakeStats();
    assert(stats.scans == 3 && stats.delayed == 1 && stats.max_interval_us == 35000);
    assert(stats.intervals == 2 && stats.elapsed_us == 51501);
    assert(timing.TakeStats().scans == 0);
    timing.Complete(58000);
    const auto next_stats = timing.TakeStats();
    assert(next_stats.scans == 1 && next_stats.delayed == 0 && next_stats.max_interval_us == 16500);
    doit_s31::ScanoutClock nominal;
    nominal.Complete(1000);
    nominal.Complete(1000 + DOIT_S31_LCD_PERIOD_US);
    const auto nominal_stats = nominal.TakeStats();
    assert(nominal_stats.intervals == 1 && nominal_stats.elapsed_us == DOIT_S31_LCD_PERIOD_US);
    assert(nominal_stats.delayed == 0);
    puts("DOIT-S31: VSYNC completion fences, scan-stall counters and timestamp/counter wraps passed");
}

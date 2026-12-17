// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <atomic>

namespace doit_s31 {
// Call before individual codec/SCCB transactions, outside the I2C driver lock.
void DeferControl();

// Suppress idle health probes during setup. Real touch IRQs retain priority.
class ControlActivity {
public:
    ControlActivity() { ++active_; }
    ~ControlActivity() { --active_; }
    ControlActivity(const ControlActivity&) = delete;
    ControlActivity& operator=(const ControlActivity&) = delete;
    static bool Busy() { return active_.load() != 0; }
private:
    inline static std::atomic<unsigned> active_{0};
};
} // namespace doit_s31

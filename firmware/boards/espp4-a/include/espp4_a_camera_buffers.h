// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <cstddef>
#include <cstdint>
namespace espp4_a {
inline bool CameraFrameFresh(uint32_t ready_us, uint32_t now_us) {
    return uint32_t(now_us - ready_us) <= 80000;
}
// Access under the same lock in the CSI callbacks and the capture worker.
// The driver starts the next DMA transfer before reporting the completion.
struct CameraBuffers {
    void* active = nullptr;
    void* ready = nullptr;
    void* held = nullptr;
    uint32_t ready_us = 0;

    __attribute__((always_inline)) void* Next(void* first, void* second) {
        void* next = active == first ? second : first;
        if (next == held) next = active;
        if (next == ready) ready = nullptr;
        active = next;
        return next;
    }
    __attribute__((always_inline)) bool Complete(void* finished, size_t received, size_t required, uint32_t now) {
        if (!finished || finished == active || finished == held || received < required) return false;
        ready = finished;
        ready_us = now;
        return true;
    }
    const void* Take(uint32_t& timestamp) {
        if (!ready || held) return nullptr;
        held = ready;
        ready = nullptr;
        timestamp = ready_us;
        return held;
    }
};
}

// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <array>
#include <cstdint>
#include <pxa_board_common/display_completion.h>

namespace m5stack_tab5 {
// Caller serializes task/ISR access.
class ScanTiming {
public:
    struct Stats {
        uint32_t scans = 0, delayed = 0, max_interval_us = 0;
    };
    __attribute__((always_inline)) void Record(uint32_t timestamp_low) {
        if (have_previous_) {
            const uint32_t interval = timestamp_low - previous_us_;
            if (interval > stats_.max_interval_us) stats_.max_interval_us = interval;
            if (interval > 20000) ++stats_.delayed;
        }
        previous_us_ = timestamp_low; have_previous_ = true; ++stats_.scans;
    }
    Stats TakeStats() { const auto result = stats_; stats_ = {}; return result; }
private:
    uint32_t previous_us_ = 0;
    bool have_previous_ = false;
    Stats stats_{};
};

// The first DMA EOF after submission latches the new buffer. The following
// EOF proves that its complete image was scanned.
class ScanoutClock {
public:
    explicit ScanoutClock(uint32_t epoch = 0) : epoch_(epoch) {}
    // This entire operation must stay in the cache-safe DMA callback.
    __attribute__((always_inline)) void Complete(uint32_t timestamp_low) {
        timing_.Record(timestamp_low);
        timestamps_[++epoch_ % timestamps_.size()] = timestamp_low;
    }
    ScanTiming::Stats TakeStats() { return timing_.TakeStats(); }
    uint32_t Fence() const { return epoch_ + 2; }
    // At the first future EOF the driver has switched to the submitted
    // buffer. The other native buffer is reusable while this one scans;
    // frame statistics/captures still wait for its second EOF via Timestamp.
    bool Latched(uint32_t completion_fence) const {
        return int32_t(epoch_ - (completion_fence - 1)) >= 0;
    }
    bool Timestamp(uint32_t fence, uint64_t observed_us, uint64_t& completed_us) const {
        if (int32_t(epoch_ - fence) < 0) return false;
        // A long task stall can overwrite the ring. Use the latest actual EOF
        // in that case, conservatively reporting a later presentation time.
        const uint32_t event = epoch_ - fence < timestamps_.size() ? fence : epoch_;
        completed_us = pxa_board_common::DisplayCompletionTimestamp(
            observed_us, timestamps_[event % timestamps_.size()]);
        return true;
    }
private:
    uint32_t epoch_;
    ScanTiming timing_;
    std::array<uint32_t, 64> timestamps_{};
};

// Native buffers become reusable at the latch, independently of the later
// complete-scan fence used for capture and presentation statistics.
class ScanoutBuffers {
public:
    void Submit(unsigned buffer, uint32_t fence) {
        next_ = buffer;
        fence_ = fence;
        waiting_ = true;
    }
    bool Poll(const ScanoutClock& clock) {
        if (waiting_ && clock.Latched(fence_)) {
            current_ = next_;
            waiting_ = false;
        }
        return !waiting_;
    }
    bool Waiting() const { return waiting_; }
    unsigned Current() const { return current_; }
private:
    uint32_t fence_ = 0;
    unsigned current_ = 0, next_ = 0;
    bool waiting_ = false;
};
} // namespace m5stack_tab5

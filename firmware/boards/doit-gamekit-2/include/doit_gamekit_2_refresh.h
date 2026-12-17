#pragma once
#include <cstdint>

namespace doit_gamekit_2 {
// Independent monotonic deadlines share the UI task's single timed wait.
// A Surface notification must never advance the input or status clocks.
class BoardDeadline {
public:
    uint32_t Remaining(uint32_t now) const {
        const uint32_t elapsed = now - start_;
        return elapsed >= period_ ? 0 : period_ - elapsed;
    }
    void Arm(uint32_t now, uint32_t period) { start_ = now; period_ = period; }
private:
    uint32_t start_ = 0, period_ = 0;
};

// The FT6336U shares the display task. A failed transaction can already
// exceed a poll period, so start the next delay *after* the failed read.
class TouchRetry {
public:
    bool healthy() const { return failures_ == 0; }
    bool reset_low() const { return reset_low_; }
    uint32_t Failed() {
        if (failures_ < 4) ++failures_;
        if (failures_ == 3) {
            reset_low_ = true;
            return 20;
        }
        return failures_ == 1 ? 20 : failures_ == 2 ? 60 : 1000;
    }
    uint32_t ReleaseReset() {
        reset_low_ = false;
        return 300; // FT6336U Trsi, as at power-on.
    }
    void Succeeded() { failures_ = 0; }
private:
    uint8_t failures_ = 0;
    bool reset_low_ = false;
};

// Leave a short full-rate tail for debounce, touch-up and pointer delivery.
class DirectUiPacing {
public:
    bool Quiet(uint32_t now, bool direct, bool input) {
        if (!direct || input) activity_.Arm(now, 48);
        return direct && !input && !activity_.Remaining(now);
    }
private:
    BoardDeadline activity_;
};


// All operations are serialized by lv_lock. Producers post work without
// touching LVGL timers. The display owner drains at most one batch per wake.
class BoardUiQueue {
public:
    using Callback = void (*)(void*);
    using Alarm = void (*)();
    bool Post(Callback fn, void* arg) {
        if (!fn || count_ == capacity) return false;
        jobs_[(first_ + count_) % capacity] = {fn, arg};
        ++count_;
        return true;
    }
    bool Schedule(Alarm fn, uint32_t now, uint32_t delay) {
        if (!fn) return false;
        AlarmSlot* free = nullptr;
        for (auto& alarm : alarms_) {
            if (alarm.fn == fn) { free = &alarm; break; }
            if (!alarm.fn) free = &alarm;
        }
        if (!free) return false;
        free->fn = delay ? fn : nullptr;
        free->deadline.Arm(now, delay);
        return true;
    }
    void Drain(uint32_t now) {
        for (auto& alarm : alarms_) {
            if (alarm.fn && !alarm.deadline.Remaining(now)) {
                Alarm fn = alarm.fn;
                alarm.fn = nullptr;
                fn();
            }
        }
        for (unsigned left = count_; left; --left) {
            Job job = jobs_[first_];
            first_ = (first_ + 1) % capacity;
            --count_;
            job.fn(job.arg);
        }
    }
private:
    static constexpr unsigned capacity = 16;
    struct Job { Callback fn; void* arg; };
    struct AlarmSlot { Alarm fn; BoardDeadline deadline; };
    Job jobs_[capacity]{};
    AlarmSlot alarms_[2]{}; // launch overlay and notification
    unsigned first_ = 0, count_ = 0;
};

// UI-task-owned classification of LVGL refreshes. INVALIDATE_AREA is also
// emitted for buffer rounding during rendering; those events are not content.
class RefreshTracker {
public:
    void Invalidated() {
        if (!rendering_ && !issuing_diagnostic_) content_pending_ = true;
    }
    void BeginDiagnosticInvalidation() {
        diagnostic_pending_ = true;
        issuing_diagnostic_ = true;
    }
    void EndDiagnosticInvalidation() { issuing_diagnostic_ = false; }
    void BeginRender() {
        content_ = content_pending_ || !diagnostic_pending_;
        content_pending_ = diagnostic_pending_ = false;
        rendering_ = true;
    }
    void EndRender() { rendering_ = false; }
    bool pending() const { return content_pending_ || diagnostic_pending_; }
    bool content() const { return content_; }
private:
    bool content_pending_ = true, diagnostic_pending_ = false;
    bool issuing_diagnostic_ = false, rendering_ = false, content_ = true;
};
}

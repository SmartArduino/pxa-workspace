// SPDX-License-Identifier: MIT
#include "t_deck.h"
#include <algorithm>
#include <cstring>
#include <esp_timer.h>

namespace lilygo_t_deck {

bool TDeck::ConfigureDiagnostics() {
    pxadb::TestControlAdapter adapter;
    adapter.physical_input_state = [](void* context, pxadb::TestControlInputState* state) {
        if (!state) return false;
        auto* self = static_cast<TDeck*>(context);
        // Rolls and keys are momentary; the click is the only held switch.
        state->physical_buttons = self->trackball_.Pressed() ? uint32_t(A) : 0;
        state->physical_active = self->physical_active_.load();
        return true;
    };
    adapter.context = this;
    adapter.width = kWidth; adapter.height = kHeight;
    adapter.max_pointers = kDebugPointers;
    adapter.route_pointer_down = [](void* context) {
        auto* self = static_cast<TDeck*>(context);
        self->wake_requested_.store(true);
        return !self->physical_active_.load();
    };
    adapter.inject_pointer = [](void* context, uint8_t id, uint16_t x, uint16_t y, bool pressed) {
        auto* self = static_cast<TDeck*>(context);
        if (id >= kDebugPointers || x >= kWidth || y >= kHeight || self->physical_active_.load()) return false;
        if (!self->remote_pointers_[id]) {
            if (!self->LockDisplay(1000)) return false;
            lv_lock();
            const bool ready = self->CreateRemotePointer(id);
            lv_unlock();self->UnlockDisplay();
            if (!ready) return false;
        }
        portENTER_CRITICAL(&self->remote_lock_);
        const bool accepted = !self->physical_active_.load() &&
            self->remote_samples_.Push(id, x, y, pressed);
        portEXIT_CRITICAL(&self->remote_lock_);
        if (accepted) self->remote_pointer_wakes_.fetch_or(1u << id, std::memory_order_release);
        return accepted;
    };
    adapter.cancel_pointer = [](void* context, uint8_t id) {
        auto* self = static_cast<TDeck*>(context);
        portENTER_CRITICAL(&self->remote_lock_);
        const bool accepted = self->remote_samples_.Cancel(id);
        portEXIT_CRITICAL(&self->remote_lock_);
        if (accepted) self->remote_pointer_wakes_.fetch_or(1u << id, std::memory_order_release);
        return accepted;
    };
    adapter.route_key = [](void* context, pxadb::TestControlKey key) {
        auto* self = static_cast<TDeck*>(context);
        return xQueueSend(self->remote_keys_, &key, 0) == pdTRUE;
    };
    adapter.inject_controller = [](void* context, uint8_t controller,
                                    bool connected, uint32_t buttons) {
        auto* self = static_cast<TDeck*>(context);
        if (controller || buttons > 4095 || self->physical_active_.load()) return false;
        self->remote_controller_.store((1u << 16) |
            (connected ? (1u << 17) : 0) | buttons);
        self->wake_requested_.store(true);
        return true;
    };
    adapter.cancel_controller = [](void* context) {
        static_cast<TDeck*>(context)->remote_controller_.store(0);
    };
    adapter.set_input_takeover_callback = [](void* context, pxadb::TestControlTakeoverCallback callback, void* argument) {
        auto* self = static_cast<TDeck*>(context);
        if (!self->LockDisplay(1000)) return;
        lv_lock();
        self->takeover_ = callback; self->takeover_context_ = argument;
        lv_unlock(); self->UnlockDisplay();
    };
    adapter.capture_rgb565 = [](void* context, uint16_t* pixels, size_t count, bool after_present,
                                pxadb::TestControlCaptureInfo* info) {
        auto* self = static_cast<TDeck*>(context);
        if (!info) return false;
        if (after_present) {
            if (!self->LockDisplay(1000)) return false;
            lv_lock();
            const uint32_t before = self->completed_frames_.load();
            self->refresh_.BeginDiagnosticInvalidation();
            lv_obj_invalidate(lv_display_get_screen_active(self->display_));
            self->refresh_.EndDiagnosticInvalidation();
            lv_unlock(); self->UnlockDisplay();
            const TickType_t started = xTaskGetTickCount();
            while (self->completed_frames_.load() == before) {
                if (xTaskGetTickCount() - started > pdMS_TO_TICKS(1000)) return false;
                vTaskDelay(pdMS_TO_TICKS(5));
            }
        }
        return self->Capture(pixels, count, info);
    };
    adapter.presentation_fps_x10 = [](void*) {
        return pxa_board_performance_refresh();
    };
    const auto result = pxadb::ConfigureTestControl(&adapter);
    return result == ESP_OK || result == ESP_ERR_NOT_SUPPORTED;
}

}  // namespace lilygo_t_deck

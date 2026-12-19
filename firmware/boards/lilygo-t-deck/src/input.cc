// SPDX-License-Identifier: MIT
#include "t_deck.h"
#include <algorithm>
#include <cstring>
#include <esp_app_desc.h>
#include <esp_log.h>
#include <esp_timer.h>

namespace lilygo_t_deck {

bool TDeck::RegisterInteraction() {
    const auto* app = esp_app_get_description();
    if (!app || !app->project_name[0] || !app->version[0] ||
        !std::memchr(app->project_name, 0, sizeof(app->project_name)) ||
        !std::memchr(app->version, 0, sizeof(app->version))) return false;
    uint8_t any = 0, common = 0xff;
    for (const auto byte : app->app_elf_sha256) { any |= byte; common &= byte; }
    if (!any || common == 0xff) return false;
    static const std::array<char, 65> build_id = [app] {
        std::array<char, 65> text{};
        static constexpr char hex[] = "0123456789abcdef";
        for (size_t i = 0; i < sizeof(app->app_elf_sha256); ++i) {
            text[i * 2] = hex[app->app_elf_sha256[i] >> 4];
            text[i * 2 + 1] = hex[app->app_elf_sha256[i] & 15];
        }
        return text;
    }();
    const unsigned contacts = PhysicalTouchContacts(
        touch_ready_, touch_pointers_[0] != nullptr, touch_pointers_[1] != nullptr);
#if CONFIG_PXA_TDECK_TOUCH
    constexpr bool touch_enabled = true;
#else
    constexpr bool touch_enabled = false;
#endif
    static const auto descriptor = InteractionDescription(app->project_name,
        app->version, build_id.data(), touch_enabled, contacts);
    return pxa_host_interaction_register(&descriptor);
}

// A released pointer has no new input for LVGL. Keep normal timer mode so
// held contacts repeat, and DOWN/UP samples queued together drain in order.
static void WakePointer(lv_indev_t* pointer) {
    if (!pointer) return;
    auto* timer = lv_indev_get_read_timer(pointer);
    if (lv_timer_get_paused(timer)) {
        lv_timer_resume(timer);
        lv_timer_ready(timer);
    }
}

void TDeck::WakeRemotePointers() {
    if (!remote_pointer_wakes_.load(std::memory_order_relaxed)) return;
    const auto mask = remote_pointer_wakes_.exchange(0, std::memory_order_acquire);
    for (unsigned id = 0; id < kDebugPointers; ++id)
        if (mask & (1u << id)) WakePointer(remote_pointers_[id]);
}

// Called with the display lock held. Additional diagnostic fingers are lazy.
bool TDeck::CreateRemotePointer(uint8_t id) {
    if (id >= kDebugPointers) return false;
    if (remote_pointers_[id]) return true;
    auto* pointer = lv_indev_create();
    if (!pointer) return false;
    lv_indev_set_type(pointer, LV_INDEV_TYPE_POINTER);
    lv_indev_set_disp(pointer, display_);
    lv_indev_set_driver_data(pointer, this);
    lv_indev_set_user_data(pointer, reinterpret_cast<void*>(static_cast<uintptr_t>(id)));
    lv_indev_set_read_cb(pointer, [](lv_indev_t* device, lv_indev_data_t* data) {
        auto* self = static_cast<TDeck*>(lv_indev_get_driver_data(device));
        const auto id = static_cast<uint8_t>(reinterpret_cast<uintptr_t>(lv_indev_get_user_data(device)));
        bool more = false;
        portENTER_CRITICAL(&self->remote_lock_);
        const auto sample = self->remote_samples_.Read(id, more);
        portEXIT_CRITICAL(&self->remote_lock_);
        if (sample.pressed) self->touch_mode_ = true;
        if (sample.cancel) lv_indev_wait_release(device);
        data->point = {sample.x, sample.y};
        data->timestamp = lv_tick_get();
        data->state = sample.pressed ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
        data->continue_reading = more;
        if (!sample.pressed && !more) lv_timer_pause(lv_indev_get_read_timer(device));
    });
    lv_timer_set_period(lv_indev_get_read_timer(pointer), 5);
    remote_pointers_[id] = pointer;
    return true;
}

bool TDeck::InitializeInput() {
    if (!trackball_.Initialize()) ESP_LOGW(kTag, "Trackball unavailable");
    if (i2c_ && !keyboard_.Initialize(i2c_)) ESP_LOGW(kTag, "Keyboard unavailable");
    remote_keys_ = xQueueCreate(8, sizeof(pxadb::TestControlKey));
    if (!remote_keys_ || !LockDisplay(1000)) return false;
    lv_lock();
    const bool remote_ready = CreateRemotePointer(0);
    auto* poll = lv_timer_create([](lv_timer_t* timer) {
        static_cast<TDeck*>(lv_timer_get_user_data(timer))->PollInput();
    }, 5, this);
    auto* status = lv_timer_create([](lv_timer_t* timer) {
        static_cast<TDeck*>(lv_timer_get_user_data(timer))->PublishStatus();
    }, 1000, this);
    const bool navigation_ready = navigation_.Initialize(display_);
    navigation_.SetTextActivation(this, [](void* context, lv_obj_t* object) {
        auto* self = static_cast<TDeck*>(context);
        if (self->ui_) (void)pxsys_reference_lvgl_key_activate(self->ui_, object);
    });
    lv_unlock();
    UnlockDisplay();
    return remote_ready && poll && status && navigation_ready;
}

bool TDeck::InitializeTouch() {
    if (!touch_.Initialize(i2c_) || !LockDisplay(1000)) return false;
    lv_lock();
    bool ready = true;
    for (uint8_t id = 0; id < 2; ++id) {
        auto* pointer = lv_indev_create();
        if (!pointer) { ready = false; break; }
        touch_pointers_[id] = pointer;
        lv_indev_set_type(pointer, LV_INDEV_TYPE_POINTER);
        lv_indev_set_disp(pointer, display_);
        lv_indev_set_driver_data(pointer, this);
        lv_indev_set_user_data(pointer, reinterpret_cast<void*>(uintptr_t(id)));
        lv_indev_set_read_cb(pointer, [](lv_indev_t* device, lv_indev_data_t* data) {
            auto* self = static_cast<TDeck*>(lv_indev_get_driver_data(device));
            const auto id = uint8_t(reinterpret_cast<uintptr_t>(lv_indev_get_user_data(device)));
            bool more = false;
            const auto sample = self->touch_samples_.Read(id, more);
            if (sample.cancel) lv_indev_wait_release(device);
            data->point = {sample.x, sample.y};
            data->timestamp = lv_tick_get();
            data->state = sample.pressed ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
            data->continue_reading = more;
            if (!sample.pressed && !more) lv_timer_pause(lv_indev_get_read_timer(device));
        });
        lv_timer_set_period(lv_indev_get_read_timer(pointer), 5);
    }
    if (!ready) for (auto*& pointer : touch_pointers_) {
        if (pointer) lv_indev_delete(pointer);
        pointer = nullptr;
    }
    touch_success_tick_ = lv_tick_get();
    lv_unlock();
    UnlockDisplay();
    return ready;
}

void TDeck::CancelTouch() {
    for (uint8_t id = 0; id < 2; ++id) {
        (void)touch_samples_.Cancel(id);
        if (touch_pointers_[id]) {
            lv_indev_wait_release(touch_pointers_[id]);
            WakePointer(touch_pointers_[id]);
        }
    }
}

void TDeck::PollTouch(uint32_t now) {
    if (!touch_ready_ || now - touch_tick_ < 10) return;
    touch_tick_ = now;
    TouchReport report;
    bool fresh = false;
    if (!touch_.Read(kTouchRotation, touch_pressed_, report, fresh)) {
        if (now - touch_success_tick_ >= 100 && touch_pressed_) {
            ESP_LOGW(kTag, "Touch report timeout; cancelling physical contacts");
            CancelTouch();
            touch_slots_ = {};
            touch_points_ = {};
            touch_pressed_ = false;
            touch_blocked_ = true;
        }
        return;
    }
    touch_success_tick_ = now;
    if (fresh) touch_fresh_tick_ = now;
    else {
        // The controller completes a scan about every 10 ms while a finger is
        // down. Treat a longer silence as a lift it failed to report.
        if (!touch_pressed_ || now - touch_fresh_tick_ < 80) return;
        report = {};
    }
    touch_pressed_ = report.count != 0;
    if (!touch_pressed_) touch_blocked_ = false;
    const auto points = touch_slots_.Update(report);
    for (uint8_t slot = 0; slot < 2; ++slot) {
        const auto& previous = touch_points_[slot];
        const auto& next = points[slot];
        if (!touch_blocked_ && (previous.pressed || next.pressed)) WakePointer(touch_pointers_[slot]);
        if (previous.pressed && (!next.pressed || previous.id != next.id)) {
            if (!touch_blocked_) (void)touch_samples_.Push(slot, previous.x, previous.y, false);
            ESP_LOGI(kTag, "Touch UP slot=%u id=%u x=%u y=%u", slot, previous.id, previous.x, previous.y);
        }
        if (next.pressed) {
            if (!previous.pressed || previous.id != next.id)
                ESP_LOGI(kTag, "Touch DOWN slot=%u id=%u x=%u y=%u", slot, next.id, next.x, next.y);
            if (!touch_blocked_ && !touch_samples_.Push(slot, next.x, next.y, true)) {
                CancelTouch();
                touch_blocked_ = true;
            }
        }
    }
    touch_points_ = points;
}

// The keyboard types into the text field that has focus, through the same LVGL
// edit and value-changed path as the on-screen input method.
lv_obj_t* FocusedTextArea(lv_obj_t* root) {
    if (!root || !lv_obj_is_visible(root) || lv_obj_has_state(root, LV_STATE_DISABLED))
        return nullptr;
    if (lv_obj_check_type(root, &lv_textarea_class) && lv_obj_has_state(root, LV_STATE_FOCUSED))
        return root;
    const uint32_t count = lv_obj_get_child_count(root);
    for (uint32_t i = 0; i < count; ++i)
        if (auto* found = FocusedTextArea(lv_obj_get_child(root, int32_t(i)))) return found;
    return nullptr;
}

void TDeck::HandleKey(uint8_t key) {
    if (key == kKeyAltC) {
        navigation_.Cancel();
        if (ui_) (void)pxsys_reference_lvgl_home(ui_);
        return;
    }
    auto* text = FocusedTextArea(lv_display_get_layer_top(display_));
    if (!text) text = FocusedTextArea(lv_display_get_screen_active(display_));
    if (text) {
        // The widget edits, reports the change, and turns Enter on a one-line
        // field into READY, exactly as it does for the on-screen keyboard.
        uint32_t code = key == kKeyEnter ? uint32_t(LV_KEY_ENTER) :
            key == kKeyBackspace ? uint32_t(LV_KEY_BACKSPACE) : key;
        if (key == kKeyEnter || key == kKeyBackspace || (key >= 0x20 && key < 0x7f))
            lv_obj_send_event(text, LV_EVENT_KEY, &code);
        return;
    }
    if (key == kKeyBackspace) {
        navigation_.Cancel();
        Back();
        return;
    }
    pulses_.Queue(ControllerKey(key, focus_mode_));
}

void TDeck::PollInput() {
    const bool screen_was_off = !screen_on_;
    const uint32_t now = lv_tick_get();
    WakeRemotePointers();
    PollTouch(now);
    uint8_t key = keyboard_.Poll(now);
    // Rolling the ball produces pulses, not levels: completed steps become
    // short D-pad presses. Only the click is a switch that can be held.
    static constexpr uint32_t roll_buttons[LilygoTDeckTrackball::kDirections] = {
        Up, Down, Left, Right};
    bool rolled = false;
    for (int direction = 0; direction < LilygoTDeckTrackball::kDirections; ++direction) {
        uint32_t steps = steps_[direction].Update(
            trackball_.Take(LilygoTDeckTrackball::Direction(direction)),
            CONFIG_PXA_TDECK_TRACKBALL_STEP_EDGES, now);
        rolled |= steps != 0;
        for (; steps; --steps) pulses_.Queue(roll_buttons[direction]);
    }
    const uint32_t raw = trackball_.Pressed() ? uint32_t(A) : 0;
    const bool device_input = raw || key || rolled;
    const uint32_t physical = (device_input ? 1u : 0) |
        (touch_pressed_ || touch_samples_.active() ? 1u << 31 : 0);
    physical_active_.store(physical != 0);
    if (physical && !previous_raw_) {
        remote_controller_.store(0);
        portENTER_CRITICAL(&remote_lock_);
        remote_samples_.Clear();
        portEXIT_CRITICAL(&remote_lock_);
        for (auto* pointer : remote_pointers_) if (pointer) {
            lv_indev_wait_release(pointer);
            WakePointer(pointer);
        }
        if (takeover_) takeover_(takeover_context_);
    }
    previous_raw_ = physical;
    if (touch_pressed_) {
        touch_mode_ = true;
        navigation_.Cancel();
    } else if (device_input) touch_mode_ = false;
    if (wake_requested_.exchange(false)) {
        screen_on_ = true;
        ApplyBacklight();
        lv_display_trigger_activity(display_);
    }
    pxadb::TestControlKey remote_key;
    while (xQueueReceive(remote_keys_, &remote_key, 0) == pdTRUE) {
        switch (remote_key) {
            case pxadb::TestControlKey::kBack:
                Back(); break;
            case pxadb::TestControlKey::kHome:
                if (ui_) (void)pxsys_reference_lvgl_home(ui_);
                break;
            case pxadb::TestControlKey::kVolumeUp:
                SetVolume(uint8_t(std::min(int(audio_.volume()) + 5, 100))); break;
            case pxadb::TestControlKey::kVolumeDown:
                SetVolume(uint8_t(std::max(int(audio_.volume()) - 5, 0))); break;
        }
    }
    const uint32_t buttons = debounce_.Update(raw, now) | pulses_.Update(now);
    const uint32_t remote = remote_controller_.load();
    const bool external_gamepad = pxa_host_external_controller_connected();
    const uint32_t gamepad_buttons = external_gamepad ? 0 :
        buttons | ((remote & (1u << 17)) ? remote & 4095u : 0);
    if (gamepad_buttons && !touch_pressed_) touch_mode_ = false;
    if (screen_was_off && (gamepad_buttons || key || touch_pressed_)) {
        screen_on_ = true;
        ApplyBacklight();
        swallow_until_release_ = true;
        // The key press or roll that woke the screen is not delivered.
        pulses_.Clear();
        key = 0;
        touch_blocked_ = touch_pressed_;
        CancelTouch();
        lv_display_trigger_activity(display_);
    }
    gamepad_consumed_ = !external_gamepad && !swallow_until_release_ &&
        pxsys_reference_lvgl_handle_gamepad(ui_, gamepad_buttons);
    if (swallow_until_release_ || gamepad_consumed_) {
        // A finger joining the wake-up key sequence must also be consumed.
        if ((swallow_until_release_ || gamepad_buttons) &&
            (touch_pressed_ || touch_samples_.active())) {
            touch_blocked_ = touch_pressed_;
            CancelTouch();
        }
        if (gamepad_buttons == 0 && !touch_pressed_) swallow_until_release_ = false;
        navigation_.Cancel();
        if (gamepad_consumed_ || screen_was_off || gamepad_buttons)
            navigation_.Update(nullptr, false, 0, now);
        previous_delivered_ = 0;
        ReportController(0, now);
        return;
    }
    if (key) HandleKey(key);
    if (gamepad_buttons || key) lv_display_trigger_activity(display_);
    // Touch-only polls need neither a fresh LVGL layout nor a controller
    // focus scan. Resolve the scope again before processing any pad input.
    const bool touch_only = touch_mode_ && !gamepad_buttons;
    auto* scope = touch_only ? nullptr : NavigationScope();
    if (touch_only) navigation_.SetInputActive(false);
    const bool focus_mode = touch_only ? focus_mode_ :
        !external_gamepad && NativeNavigation(scope != nullptr,
            pxa_host_accepts_controller_input(), pxa_esp_surface_has_visible_surface());
    uint32_t delivered = gamepad_buttons;
    if (focus_mode != focus_mode_) {
        focus_mode_ = focus_mode;
        // Never turn input aimed at the previous UI into a click on the next.
        pulses_.Clear();
        swallow_until_release_ = gamepad_buttons != 0;
        delivered = 0;
        navigation_.Cancel();
    }
    if (focus_mode && (delivered & B) && !(previous_delivered_ & B)) {
        navigation_.Cancel();
        Back();
        scope = NavigationScope();
    }
    previous_delivered_ = delivered;
    navigation_.Update(scope, focus_mode && !touch_mode_, swallow_until_release_ ? 0 : delivered, now);
    ReportController(focus_mode ? 0 : delivered, now);
    if (!backlight_started_ && frame_ready_.load(std::memory_order_acquire)) {
        backlight_started_ = true;
        ApplyBacklight();
    }
}

lv_obj_t* TDeck::NavigationScope() const {
    navigation_.SetInputActive(!pxa_host_external_controller_connected() && !touch_mode_);
    // Native modal chrome takes priority over the runtime-managed PXA IME.
    auto* scope = ui_ ? pxsys_reference_lvgl_key_navigation_scope(ui_) : nullptr;
    return navigation_.ResolveScope(scope ? scope :
        static_cast<lv_obj_t*>(pxa_host_input_method_navigation_root()));
}

void TDeck::Back() {
    if (navigation_.ClosePopup()) return;
    auto* ime_root = pxa_host_input_method_navigation_root();
    if (ime_root && ime_root == NavigationScope()) {
        navigation_.Cancel();
        if (pxa_host_dismiss_input_method()) return;
    }
    if (ui_) (void)pxsys_reference_lvgl_back(ui_);
    else (void)pxa_host_runtime_back();
}

void TDeck::ReportController(uint32_t report, uint32_t now) {
    const uint32_t remote = remote_controller_.load();
    bool connected = true;
    if (remote & (1u << 16)) {
        connected = (remote & (1u << 17)) != 0;
        report = remote & 4095u;
    }
    if (gamepad_consumed_ || swallow_until_release_ || focus_mode_) report = 0;
    // Retry failed queue submissions and periodically refresh complete state,
    // including zero, so app startup/resume never inherits stale held keys.
    if (report == reported_buttons_ && connected == reported_connected_) {
        if (now - report_tick_ < 50) return;
        if (!pxa_host_accepts_controller_input()) {
            report_tick_ = now;
            return;
        }
    }
    if (pxa_host_post_controller_state(0, connected, report)) {
        reported_buttons_ = report;
        reported_connected_ = connected;
        report_tick_ = now;
    }
}

}  // namespace lilygo_t_deck

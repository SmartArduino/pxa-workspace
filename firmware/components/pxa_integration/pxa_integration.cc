#include "sdkconfig.h"
#include "pxa_integration.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include <dirent.h>
#include <fcntl.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include <esp_app_desc.h>
#include <esp_chip_info.h>
#include <esp_err.h>
#include <esp_heap_caps.h>
#include <esp_attr.h>
#include <esp_littlefs.h>
#include <esp_log.h>
#include <esp_mac.h>
#include <esp_partition.h>
#include <esp_lvgl_port.h>
#include "src/misc/lv_text_private.h"
#include <esp_netif.h>
#include <esp_wifi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <nvs.h>
#include <pxa/pxa_host.h>
#include <pxa/pxa_esp_surface.h>
#include <pxa/pxa_esp_storage.h>
#include <pxa/pxa_esp_font_source.h>
#include <pxa/version.h>
#include <pxadb/pxadb_service.h>
#include <pxsys/esp_pxa_bridge.h>
#include <pxsys/lvgl_renderer.h>
#include <pxsys/reference_layout.h>
#include <pxsys/reference_lvgl.h>
#include <pxsys/standard_system.h>

#if defined(CONFIG_PXA_DOIT2_LCD_CLOCK_HZ)
extern "C" void pxa_gamekit_launcher_ready(size_t apps, bool preview);
#endif
#include "pxa_board_api.h"
#include "pxa_bluetooth.h"
#include "pxa_screenshot.h"
#if PXA_BLUETOOTH_AVAILABLE
#include <pxa/pxa_debug_install.h>
#include <pxa_board_common/lvgl_key_navigation.h>
#endif
#if PXA_GUEST_BLUETOOTH
#include <pxa/pxa_esp_bluetooth.h>
#include <pxsys/bluetooth_guest.h>
#endif
#include "pxa_wifi/manager.h"
#if PXA_EMBED_SYSTEM_UI_BITMAP
#include "system_ui_font.h"
#endif

namespace {
constexpr char kTag[] = "pxa_integration";
constexpr char kPreferencesNamespace[] = "pxa_user";
#if CONFIG_PXSYS_REFERENCE_UI
constexpr bool kUseReferenceUi = true;
#else
constexpr bool kUseReferenceUi = false;
#endif

struct UserPreferences {
    bool has_scheme = false;
    bool has_palette = false;
    bool has_volume = false;
    bool has_brightness = false;
    bool has_locale = false;
    uint8_t scheme = 0;
    uint8_t palette = 0;
    uint8_t contrast = PXSYS_CONTRAST_NORMAL;
    uint8_t volume = 0;
    uint8_t brightness = 0;
    char locale[PXSYS_LOCALE_TAG_MAX_BYTES + 1u] = {};
    pxsys_reference_idle_policy_t idle_policy = {30, 120, 10};
};

pxsys_standard_system_t* g_system;
pxsys_lvgl_renderer_t* g_renderer;
pxsys_esp_pxa_bridge_t* g_bridge;
pxsys_reference_lvgl_t* g_reference_ui;
#if PXA_BLUETOOTH_AVAILABLE
lv_timer_t* g_bluetooth_gamepad_timer;
pxa_board_common::KeyNavigation g_bluetooth_navigation;
struct BluetoothGamepad {
    pxa_bt_gamepad_input_t input = {};
    bool guest_input = false;
    uint32_t previous_buttons = 0;
    uint32_t refresh = 0;
    bool connected = false;
    bool pending = false;
    bool navigating = false;
    bool keypad_ready = false;
    bool touch_mode = true;
    bool suppress_until_release = false;
    uint32_t stick_direction = 0;
} g_bluetooth_gamepad;

uint32_t BluetoothNavigationButtons(BluetoothGamepad& state) {
    const auto& input = state.input;
    constexpr uint32_t directions = PXA_HOST_CONTROLLER_UP | PXA_HOST_CONTROLLER_DOWN |
                                    PXA_HOST_CONTROLLER_LEFT | PXA_HOST_CONTROLLER_RIGHT;
    if (!state.connected || (input.buttons & directions) || !(input.sticks & 1u)) {
        state.stick_direction = 0;
        return state.connected ? input.buttons : 0;
    }
    constexpr int activate = 15700, release = 9500;
    const int x = input.axes[0], y = input.axes[1];
    const auto held_strength = [&]() {
        switch (state.stick_direction) {
            case PXA_HOST_CONTROLLER_LEFT: return -x;
            case PXA_HOST_CONTROLLER_RIGHT: return x;
            case PXA_HOST_CONTROLLER_UP: return -y;
            case PXA_HOST_CONTROLLER_DOWN: return y;
            default: return 0;
        }
    };
    if (held_strength() < release) {
        const bool horizontal = std::abs(x) >= std::abs(y);
        const int axis = horizontal ? x : y;
        state.stick_direction = std::abs(axis) < activate ? 0 :
            horizontal ? (axis < 0 ? PXA_HOST_CONTROLLER_LEFT : PXA_HOST_CONTROLLER_RIGHT) :
                         (axis < 0 ? PXA_HOST_CONTROLLER_UP : PXA_HOST_CONTROLLER_DOWN);
    }
    return input.buttons | state.stick_direction;
}

void NoteBluetoothTouch() {
    auto& state = g_bluetooth_gamepad;
    if (state.navigating && (state.input.buttons | state.stick_direction))
        state.suppress_until_release = true;
    state.touch_mode = true;
}

void BluetoothPointerPressed(lv_event_t*) {
    NoteBluetoothTouch();
}

bool IsBluetoothPointer(lv_indev_t* device, lv_display_t* display) {
    return lv_indev_get_type(device) == LV_INDEV_TYPE_POINTER &&
        lv_indev_get_display(device) == display;
}

void WatchBluetoothPointers(lv_display_t* display, bool enabled) {
    for (auto* device = lv_indev_get_next(nullptr); device; device = lv_indev_get_next(device)) {
        if (!IsBluetoothPointer(device, display)) continue;
        if (enabled) lv_indev_add_event_cb(device, BluetoothPointerPressed, LV_EVENT_PRESSED, nullptr);
        else lv_indev_remove_event_cb_with_user_data(device, BluetoothPointerPressed, nullptr);
    }
}

bool BluetoothPointerDown(lv_display_t* display) {
    for (auto* device = lv_indev_get_next(nullptr); device; device = lv_indev_get_next(device))
        if (IsBluetoothPointer(device, display) && lv_indev_get_state(device) == LV_INDEV_STATE_PRESSED)
            return true;
    return false;
}

uint32_t RouteBluetoothGamepad(const pxa_board_port_t* board, uint32_t now) {
    auto& state = g_bluetooth_gamepad;
    auto& navigation = g_bluetooth_navigation;
    const uint32_t raw = BluetoothNavigationButtons(state);
    state.guest_input = false;
    const uint32_t previous = state.previous_buttons;
    state.previous_buttons = raw;

    if (!state.connected) {
        if (previous) pxsys_reference_lvgl_handle_gamepad(g_reference_ui, 0);
        if (state.keypad_ready) {
            navigation.Deinitialize();
            state.keypad_ready = false;
        }
        state.navigating = state.suppress_until_release = false;
        state.touch_mode = true;
        return 0;
    }
    auto* display = board->display(board->context);
    const bool pointer_down = BluetoothPointerDown(display);
    if (pointer_down) NoteBluetoothTouch();
    if (state.touch_mode && state.keypad_ready && lv_indev_get_group(navigation.keypad())) {
        navigation.Cancel();
        navigation.SetInputActive(false);
    }
    if (raw && display) lv_display_trigger_activity(display);
    const bool woke = raw && !previous && board->wake_for_gamepad &&
        board->wake_for_gamepad(board->context);
    const bool input_blocked = pxa_install_input_blocked();
    if (woke || (raw && input_blocked)) state.suppress_until_release = true;
    const bool suppressed = state.suppress_until_release;
    if (!raw) state.suppress_until_release = false;
    const bool consumed = !suppressed && pxsys_reference_lvgl_handle_gamepad(g_reference_ui, raw);

    auto* scope = g_reference_ui ? pxsys_reference_lvgl_key_navigation_scope(g_reference_ui) : nullptr;
    auto* ime = static_cast<lv_obj_t*>(pxa_host_input_method_navigation_root());
    const bool allowed = g_reference_ui && !consumed && !suppressed && !input_blocked;
    if (allowed && !pointer_down && (raw & ~previous)) state.touch_mode = false;
    if (allowed && !state.touch_mode && !state.keypad_ready) {
        state.keypad_ready = navigation.Initialize(display);
        if (state.keypad_ready) {
            navigation.SetTextActivation(nullptr, [](void*, lv_obj_t* editor) {
                (void)pxsys_reference_lvgl_key_activate(g_reference_ui, editor);
            });
        }
    }
    if (state.keypad_ready && allowed) scope = navigation.ResolveScope(scope ? scope : ime);
    const bool navigating = allowed &&
        (scope || pxsys_reference_lvgl_is_system_page_visible(g_reference_ui));
    const bool focus = navigating && !state.touch_mode;
    if (navigating != state.navigating && (raw & previous)) {
        state.suppress_until_release = true;
        if (state.keypad_ready) navigation.Cancel();
    }
    state.navigating = navigating;
    const uint32_t buttons = allowed && !state.suppress_until_release ? raw : 0;
    if (focus && (buttons & ~previous & PXA_HOST_CONTROLLER_B)) {
        if (!(state.keypad_ready && navigation.ClosePopup()) &&
            !(scope && scope == ime && pxa_host_dismiss_input_method())) {
            if (state.keypad_ready) navigation.Cancel();
            (void)pxsys_reference_lvgl_back(g_reference_ui);
        }
        state.suppress_until_release = true;
        return 0;
    }
    if (state.keypad_ready) {
        navigation.SetInputActive(focus);
        if (focus && !scope) {
            if (auto* launcher = pxsys_reference_lvgl_launcher_focus_scope(g_reference_ui)) {
                // Attach the keypad first so the launcher can restore the
                // visible page's tile and build its off-page focus targets.
                (void)pxsys_reference_lvgl_key_navigation_scope(g_reference_ui);
                scope = launcher;
            }
        }
        navigation.Update(scope, focus, focus ? buttons : 0, now);
    }
    state.guest_input = !(input_blocked || consumed || suppressed || navigating || state.suppress_until_release);
    return state.guest_input ? state.input.buttons : 0;
}

void PollBluetoothGamepad(lv_timer_t* timer) {
    pxa_bluetooth_poll();
    auto& state = g_bluetooth_gamepad;
    const auto* board = pxa_board_current();
    const uint32_t now = lv_tick_get();
    const bool accepts = pxa_host_accepts_controller_input();
    for (unsigned i = 0; i < 16; ++i) {
        bool transition = false;
        if (!state.pending) {
            transition = pxa_bluetooth_gamepad_state(&state.input, &state.connected);
        }
        const uint32_t buttons = RouteBluetoothGamepad(board, now);
        const bool refresh = state.connected && accepts && now - state.refresh >= (state.input.sticks ? 24 : 50);
        if (!state.pending && !transition && !refresh) break;
        const bool posted = pxa_host_post_external_gamepad(state.connected, buttons,
            state.guest_input ? state.input.stick_buttons : 0,
            state.guest_input ? state.input.sticks : 0, state.input.axes);
        state.pending = accepts && !posted;
        if (state.pending) break;
        state.refresh = now;
    }
    lv_timer_set_period(timer, state.connected || state.pending ? 8 : 100);
}
#endif

lv_obj_t* g_reference_ui_viewport;
bool g_display_observer_registered;
lv_font_t* g_typography_fonts[PXSYS_TYPOGRAPHY_ROLE_COUNT];
#if CONFIG_LV_USE_FREETYPE && !PXA_SYSTEM_UI_BITMAP_P4 && !PXA_SYSTEM_UI_BITMAP_GAMEKIT2
lv_timer_t* g_settings_font_timer;
struct {
    size_t label;
    uint32_t offset;
    unsigned glyphs;
    char text[128];
} g_settings_font_warmup;
#endif
pxa_esp_font_source_t* g_typography_source;
UserPreferences g_preferences;
bool g_theme_observer_registered = false;
bool g_status_observer_registered = false;
bool g_locale_observer_registered = false;
bool g_theme_observer_seen = false;
bool g_status_observer_seen = false;
bool g_locale_observer_seen = false;
uint8_t g_observed_volume = 0;
uint8_t g_observed_brightness = 0;

void LoadUserPreferences() {
    g_preferences = {};
    g_locale_observer_seen = false;
    nvs_handle_t handle;
    if (nvs_open(kPreferencesNamespace, NVS_READONLY, &handle) != ESP_OK)
        return;
    g_preferences.has_scheme =
        nvs_get_u8(handle, "scheme", &g_preferences.scheme) == ESP_OK &&
        g_preferences.scheme <= PXSYS_COLOR_SCHEME_DARK;
    g_preferences.has_palette =
        nvs_get_u8(handle, "palette", &g_preferences.palette) == ESP_OK &&
        g_preferences.palette < PXSYS_THEME_PALETTE_COUNT;
    uint8_t contrast;
    if (nvs_get_u8(handle, "contrast", &contrast) == ESP_OK &&
        contrast <= PXSYS_CONTRAST_HIGH)
        g_preferences.contrast = contrast;
    g_preferences.has_volume =
        nvs_get_u8(handle, "volume", &g_preferences.volume) == ESP_OK &&
        g_preferences.volume <= 100;
    g_preferences.has_brightness =
        nvs_get_u8(handle, "bright", &g_preferences.brightness) == ESP_OK &&
        g_preferences.brightness >= 2 && g_preferences.brightness <= 100;
    size_t locale_bytes = sizeof(g_preferences.locale);
    pxsys_locale_snapshot_t locale = {};
    if (nvs_get_str(handle, "locale", g_preferences.locale, &locale_bytes) == ESP_OK &&
        locale_bytes >= 3 && locale_bytes <= sizeof(g_preferences.locale) &&
        g_preferences.locale[locale_bytes - 1u] == '\0' &&
        pxsys_locale_snapshot_init(&locale,
            pxsys_string(g_preferences.locale, locale_bytes - 1u)) == PXSYS_STATUS_OK) {
        std::memcpy(g_preferences.locale, locale.tag, locale.tag_size + 1u);
        g_preferences.has_locale = true;
    }
    pxsys_reference_idle_policy_t saved = {};
    if (nvs_get_u16(handle, "dim_sec", &saved.dim_after_seconds) == ESP_OK &&
        nvs_get_u16(handle, "lock_sec", &saved.lock_after_seconds) == ESP_OK &&
        nvs_get_u8(handle, "dim_pct", &saved.dim_percent) == ESP_OK &&
        saved.dim_after_seconds >= 15 && saved.dim_after_seconds <= 600 &&
        saved.lock_after_seconds > saved.dim_after_seconds &&
        saved.lock_after_seconds <= 900 &&
        saved.dim_percent >= 2 && saved.dim_percent <= 100)
        g_preferences.idle_policy = saved;
    nvs_close(handle);
}

const char* InitialLocale(const char* product_default) {
    return g_preferences.has_locale ? g_preferences.locale : product_default;
}

void SaveLocale(void*, const pxsys_locale_snapshot_t* locale) {
    if (pxsys_locale_snapshot_validate(locale) != PXSYS_STATUS_OK) return;
    /* Subscription immediately publishes its initial snapshot. Do not write
     * the product default back over an absent preference during startup. */
    if (!g_locale_observer_seen) {
        g_locale_observer_seen = true;
        return;
    }
    if (g_preferences.has_locale &&
        std::strcmp(g_preferences.locale, locale->tag) == 0) return;
    nvs_handle_t handle;
    if (nvs_open(kPreferencesNamespace, NVS_READWRITE, &handle) != ESP_OK) return;
    esp_err_t result = nvs_set_str(handle, "locale", locale->tag);
    if (result == ESP_OK) result = nvs_commit(handle);
    nvs_close(handle);
    if (result == ESP_OK) {
        std::memcpy(g_preferences.locale, locale->tag, locale->tag_size + 1u);
        g_preferences.has_locale = true;
    } else {
        ESP_LOGW(kTag, "Could not save language: %s", esp_err_to_name(result));
    }
}

bool SaveIdlePolicy(void*, const pxsys_reference_idle_policy_t* policy) {
    if (policy == nullptr || policy->dim_after_seconds < 15 ||
        policy->dim_after_seconds > 600 ||
        policy->lock_after_seconds <= policy->dim_after_seconds ||
        policy->lock_after_seconds > 900 ||
        policy->dim_percent < 2 || policy->dim_percent > 100)
        return false;
    nvs_handle_t handle;
    if (nvs_open(kPreferencesNamespace, NVS_READWRITE, &handle) != ESP_OK)
        return false;
    esp_err_t result = nvs_set_u16(handle, "dim_sec",
                                   policy->dim_after_seconds);
    if (result == ESP_OK)
        result = nvs_set_u16(handle, "lock_sec", policy->lock_after_seconds);
    if (result == ESP_OK)
        result = nvs_set_u8(handle, "dim_pct", policy->dim_percent);
    if (result == ESP_OK) result = nvs_commit(handle);
    nvs_close(handle);
    if (result != ESP_OK) {
        ESP_LOGW(kTag, "Could not save display timeout: %s",
                 esp_err_to_name(result));
        return false;
    }
    g_preferences.idle_policy = *policy;
    return true;
}

void ApplyIdleDim(void* context, bool enabled, uint8_t percent) {
    const auto* board = static_cast<const pxa_board_port_t*>(context);
    if (board != nullptr && board->set_idle_dim != nullptr)
        board->set_idle_dim(board->context, enabled, percent);
}

void IdleScreenOff(void* context) {
    const auto* board = static_cast<const pxa_board_port_t*>(context);
    if (board != nullptr && board->idle_screen_off != nullptr)
        board->idle_screen_off(board->context);
}

void SaveTheme(void*, const pxsys_theme_snapshot_t* theme) {
    if (theme != nullptr)
        pxa_board_performance_set_light_theme(theme->effective_scheme == PXSYS_COLOR_SCHEME_LIGHT);
    if (theme == nullptr || !g_theme_observer_seen) {
        g_theme_observer_seen = true;
        return;
    }
    uint8_t palette = PXSYS_THEME_PALETTE_BLUE;
    if (theme->theme_id_size != 0) {
        bool found = false;
        for (uint8_t index = PXSYS_THEME_PALETTE_TEAL;
             index < PXSYS_THEME_PALETTE_COUNT; ++index) {
            const char* name = pxsys_theme_palette_name(
                static_cast<pxsys_theme_palette_t>(index));
            if (theme->theme_id_size == std::strlen(name) &&
                std::memcmp(theme->theme_id, name, theme->theme_id_size) == 0) {
                palette = index;
                found = true;
                break;
            }
        }
        if (!found) return;
    }
    const uint8_t scheme = static_cast<uint8_t>(theme->effective_scheme);
    const uint8_t contrast = static_cast<uint8_t>(theme->contrast);
    if (g_preferences.has_scheme && g_preferences.has_palette &&
        g_preferences.scheme == scheme && g_preferences.palette == palette &&
        g_preferences.contrast == contrast)
        return;
    nvs_handle_t handle;
    if (nvs_open(kPreferencesNamespace, NVS_READWRITE, &handle) != ESP_OK)
        return;
    esp_err_t result = nvs_set_u8(handle, "scheme", scheme);
    if (result == ESP_OK) result = nvs_set_u8(handle, "palette", palette);
    if (result == ESP_OK) result = nvs_set_u8(handle, "contrast", contrast);
    if (result == ESP_OK) result = nvs_commit(handle);
    nvs_close(handle);
    if (result == ESP_OK) {
        g_preferences.has_scheme = g_preferences.has_palette = true;
        g_preferences.scheme = scheme;
        g_preferences.palette = palette;
        g_preferences.contrast = contrast;
    } else {
        ESP_LOGW(kTag, "Could not save theme: %s", esp_err_to_name(result));
    }
}

void SaveLevels(void*, const pxsys_system_status_snapshot_t* status) {
    if (status == nullptr) return;
    if (!g_status_observer_seen) {
        g_status_observer_seen = true;
        g_observed_volume = status->volume_percent;
        g_observed_brightness = status->brightness_percent;
        return;
    }
    const bool volume_changed =
        status->volume_supported && status->volume_percent != g_observed_volume;
    const bool brightness_changed =
        status->brightness_supported && status->brightness_percent >= 2 &&
        status->brightness_percent != g_observed_brightness;
    g_observed_volume = status->volume_percent;
    g_observed_brightness = status->brightness_percent;
    if (!volume_changed && !brightness_changed) return;
    nvs_handle_t handle;
    if (nvs_open(kPreferencesNamespace, NVS_READWRITE, &handle) != ESP_OK)
        return;
    esp_err_t result = ESP_OK;
    if (volume_changed)
        result = nvs_set_u8(handle, "volume", status->volume_percent);
    if (result == ESP_OK && brightness_changed)
        result = nvs_set_u8(handle, "bright", status->brightness_percent);
    if (result == ESP_OK) result = nvs_commit(handle);
    nvs_close(handle);
    if (result == ESP_OK) {
        if (volume_changed) {
            g_preferences.has_volume = true;
            g_preferences.volume = status->volume_percent;
        }
        if (brightness_changed) {
            g_preferences.has_brightness = true;
            g_preferences.brightness = status->brightness_percent;
        }
    } else {
        ESP_LOGW(kTag, "Could not save levels: %s", esp_err_to_name(result));
    }
}

const lv_font_t* const kTypographySymbolFallbacks[
    PXSYS_TYPOGRAPHY_ROLE_COUNT] = {
        &lv_font_montserrat_20,
        &lv_font_montserrat_20,
        &lv_font_montserrat_20,
        &lv_font_montserrat_14,
        &lv_font_montserrat_14,
        &lv_font_montserrat_14,
};

void* Allocate(void*, size_t size) { return std::malloc(size); }
void Release(void*, void* memory) { std::free(memory); }

lv_obj_t* CreateReferenceUiViewport(lv_display_t* display,
                                    uint32_t logical_width,
                                    uint32_t logical_height) {
    if (display == nullptr) return nullptr;
    lv_obj_t* const layer = lv_display_get_layer_top(display);
    if (layer == nullptr) return nullptr;
    const int32_t panel_width = lv_display_get_horizontal_resolution(display);
    const int32_t panel_height = lv_display_get_vertical_resolution(display);
    if (logical_width == static_cast<uint32_t>(panel_width) &&
        logical_height == static_cast<uint32_t>(panel_height))
        return layer;
    if (logical_width > static_cast<uint32_t>(panel_width) ||
        logical_height > static_cast<uint32_t>(panel_height)) {
        ESP_LOGE(kTag, "Logical UI %lux%lu exceeds panel %ldx%ld",
                 static_cast<unsigned long>(logical_width),
                 static_cast<unsigned long>(logical_height),
                 static_cast<long>(panel_width), static_cast<long>(panel_height));
        return nullptr;
    }

    lv_obj_t* const viewport = lv_obj_create(layer);
    if (viewport == nullptr) return nullptr;
    lv_obj_remove_style_all(viewport);
    lv_obj_set_scrollable(viewport, false);
    lv_obj_set_clickable(viewport, false);
    lv_obj_set_size(viewport, static_cast<lv_coord_t>(logical_width),
                    static_cast<lv_coord_t>(logical_height));
    lv_obj_set_pos(viewport,
                   (panel_width - static_cast<int32_t>(logical_width)) / 2,
                   (panel_height - static_cast<int32_t>(logical_height)) / 2);
    ESP_LOGI(kTag, "System UI viewport %lux%lu centered in %ldx%ld panel",
             static_cast<unsigned long>(logical_width),
             static_cast<unsigned long>(logical_height),
             static_cast<long>(panel_width), static_cast<long>(panel_height));
    return viewport;
}

bool ReadMemoryInfo(void*, uint64_t* available_bytes, uint64_t* total_bytes) {
    if (available_bytes == nullptr || total_bytes == nullptr) return false;
    const uint32_t internal_caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
    *available_bytes =
        heap_caps_get_free_size(internal_caps) +
        heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    *total_bytes =
        heap_caps_get_total_size(internal_caps) +
        heap_caps_get_total_size(MALLOC_CAP_SPIRAM);
    return *total_bytes != 0;
}

bool FullscreenPreview(const pxa_esp_surface_frame_t& frame, uint32_t width,
                       uint32_t height) {
    return frame.visible && frame.pixels != nullptr &&
        frame.format == PXA_SURFACE_FORMAT_RGB565 &&
        (frame.flags & PXA_SURFACE_FLAG_PREFER_DIRECT_SCANOUT) != 0 &&
        frame.x == 0 && frame.y == 0 && frame.width != 0 &&
        frame.height != 0 && width % frame.width == 0 &&
        height % frame.height == 0 && width / frame.width == height / frame.height &&
        frame.opaque_ui_region_count == 0 &&
        frame.stride_bytes >= frame.width * sizeof(uint16_t);
}

lv_draw_buf_t* CaptureTaskSurface(void*, const pxsys_rect_t* viewport,
                                uint32_t step) {
    auto* display = lv_display_get_default();
    if (display == nullptr) return nullptr;
    const uint32_t width = lv_display_get_horizontal_resolution(display);
    const uint32_t height = lv_display_get_vertical_resolution(display);
    if (viewport->x < 0 || viewport->y < 0 ||
        static_cast<uint32_t>(viewport->x) + viewport->width > width ||
        static_cast<uint32_t>(viewport->y) + viewport->height > height)
        return nullptr;
    pxa_esp_surface_frame_t frame = {};
    if (!pxa_esp_surface_acquire_current_for_preview(&frame)) return nullptr;
    lv_draw_buf_t* preview = nullptr;
    if (FullscreenPreview(frame, width, height)) {
        preview = lv_draw_buf_create((viewport->width + step - 1) / step,
            (viewport->height + step - 1) / step, LV_COLOR_FORMAT_RGB565,
            LV_STRIDE_AUTO);
    }
    if (preview != nullptr) {
        const auto& plane = frame.ui_alpha_plane;
        const uint32_t scale = width / frame.width;
        for (uint32_t y = 0; y < preview->header.h; ++y) {
            const int32_t sy = viewport->y + y * step;
            const auto* pixels = reinterpret_cast<const uint16_t*>(
                frame.pixels + (sy / scale) * frame.stride_bytes);
            auto* dst = static_cast<uint16_t*>(lv_draw_buf_goto_xy(preview, 0, y));
            const bool blend = !frame.suppress_guest_alpha && plane.visible &&
                plane.pixels != nullptr && plane.alpha != nullptr && sy >= plane.y &&
                sy < plane.y + plane.height;
            if (!blend && scale == step) {
                std::memcpy(dst, pixels + viewport->x / scale,
                            preview->header.w * sizeof(*dst));
                continue;
            }
            const auto* overlay = blend ? reinterpret_cast<const uint16_t*>(
                reinterpret_cast<const uint8_t*>(plane.pixels) +
                (sy - plane.y) * plane.pixel_stride_bytes) : nullptr;
            const auto* alpha = blend ? plane.alpha + (sy - plane.y) * plane.alpha_stride_bytes : nullptr;
            for (uint32_t x = 0; x < preview->header.w; ++x) {
                const int32_t sx = viewport->x + x * step;
                const uint16_t pixel = pixels[sx / scale];
                dst[x] = blend && sx >= plane.x && sx < plane.x + plane.width ?
                    pxa_esp_surface_blend_alpha_pixel(pixel, overlay[sx - plane.x],
                        alpha[sx - plane.x], plane.opacity) : pixel;
            }
        }
        lv_draw_buf_flush_cache(preview, nullptr);
    }
    pxa_esp_surface_release_frame(frame.lease);
    return preview;
}

bool CopySurfacePreview(lv_draw_buf_t* image, int32_t screen_x,
                           int32_t screen_y, uint32_t content_width,
                           uint32_t content_height, uint32_t padding,
                           uint16_t display_width, uint16_t display_height) {
    pxa_esp_surface_frame_t frame = {};
    uint16_t* captured = nullptr;
    const uint8_t* pixels = nullptr;
    uint32_t stride = 0;
    uint32_t scale = 1;
    if (pxa_esp_surface_acquire_current_for_preview(&frame)) {
        if (FullscreenPreview(frame, display_width, display_height)) {
            pixels = frame.pixels;
            stride = frame.stride_bytes;
            scale = display_width / frame.width;
        }
    } else {
        pxa_esp_surface_present_info_t info = {};
        const auto* board = pxa_board_current();
        const size_t count = static_cast<size_t>(display_width) * display_height;
        if (board != nullptr && board->capture_displayed_rgb565 != nullptr &&
            pxa_esp_surface_get_present_info(&info) && info.visible &&
            info.format == PXA_SURFACE_FORMAT_RGB565 &&
            !pxa_esp_surface_composition_required()) {
            // A tightly packed, fullscreen snapshot can receive scanout pixels
            // directly, without an equally large staging allocation.
            if (screen_x == 0 && screen_y == 0 && padding == 0 &&
                content_width == display_width && content_height == display_height &&
                image->header.w == display_width && image->header.h == display_height &&
                image->header.stride == display_width * sizeof(uint16_t)) {
                auto* destination = static_cast<uint16_t*>(lv_draw_buf_goto_xy(image, 0, 0));
                const bool copied = board->capture_displayed_rgb565(
                    board->context, destination, count);
                if (copied) lv_draw_buf_flush_cache(image, nullptr);
                return copied;
            }
            captured = static_cast<uint16_t*>(heap_caps_malloc(
                count * sizeof(uint16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
            if (captured != nullptr &&
                board->capture_displayed_rgb565(board->context, captured,
                                                 count)) {
                pixels = reinterpret_cast<const uint8_t*>(captured);
                stride = static_cast<uint32_t>(display_width) * sizeof(uint16_t);
            }
        }
    }
    if (pixels != nullptr) {
        const int32_t right = screen_x + static_cast<int32_t>(content_width);
        const int32_t bottom = screen_y + static_cast<int32_t>(content_height);
        const int32_t start_x = screen_x > 0 ? screen_x : 0;
        const int32_t start_y = screen_y > 0 ? screen_y : 0;
        const int32_t end_x = right < display_width ? right : display_width;
        const int32_t end_y = bottom < display_height ? bottom : display_height;
        const auto& plane = frame.ui_alpha_plane;
        const bool has_alpha = !frame.suppress_guest_alpha && plane.visible &&
            plane.pixels != nullptr && plane.alpha != nullptr &&
            start_x < plane.x + plane.width && end_x > plane.x;
        for (int32_t y = start_y; start_x < end_x && y < end_y; ++y) {
            const auto* row_pixels = reinterpret_cast<const uint16_t*>(
                pixels + (y / scale) * stride);
            auto* destination = static_cast<uint16_t*>(lv_draw_buf_goto_xy(
                image, padding + start_x - screen_x,
                padding + y - screen_y));
            const bool blend_row = has_alpha && y >= plane.y && y < plane.y + plane.height;
            if (scale == 1 && !blend_row) {
                std::memcpy(destination, row_pixels + start_x,
                            (end_x - start_x) * sizeof(*destination));
                continue;
            }
            const uint16_t* colors = nullptr;
            const uint8_t* alpha = nullptr;
            if (blend_row) {
                colors = reinterpret_cast<const uint16_t*>(
                    reinterpret_cast<const uint8_t*>(plane.pixels) +
                    (y - plane.y) * plane.pixel_stride_bytes);
                alpha = plane.alpha + (y - plane.y) * plane.alpha_stride_bytes;
            }
            const auto* pixel = row_pixels + start_x / scale;
            uint32_t remaining = scale - start_x % scale;
            for (int32_t x = start_x; x < end_x; ++x) {
                uint16_t color = *pixel;
                if (blend_row && x >= plane.x && x < plane.x + plane.width) {
                    color = pxa_esp_surface_blend_alpha_pixel(color, colors[x - plane.x],
                        alpha[x - plane.x], plane.opacity);
                }
                destination[x - start_x] = color;
                if (--remaining == 0) {
                    ++pixel;
                    remaining = scale;
                }
            }
        }
    }
    if (pixels != nullptr) lv_draw_buf_flush_cache(image, nullptr);
    if (frame.lease != 0) pxa_esp_surface_release_frame(frame.lease);
    if (captured != nullptr) heap_caps_free(captured);
    return pixels != nullptr;
}

void OverlaySurfacePreview(void*, lv_draw_buf_t* image, int32_t screen_x,
                           int32_t screen_y, uint32_t content_width,
                           uint32_t content_height, uint32_t padding,
                           uint16_t display_width, uint16_t display_height) {
    (void)CopySurfacePreview(image, screen_x, screen_y, content_width,
                             content_height, padding, display_width, display_height);
}

lv_draw_buf_t* CaptureApplicationSurface(void*, lv_obj_t* application) {
    if (!pxa_esp_surface_has_visible_surface()) return nullptr;
    lv_obj_update_layout(application);
    lv_area_t bounds;
    lv_obj_get_coords(application, &bounds);
    lv_draw_buf_t* snapshot = lv_snapshot_take(application, LV_COLOR_FORMAT_RGB565);
    if (snapshot == nullptr) return nullptr;
    const auto width = lv_obj_get_width(application);
    const auto height = lv_obj_get_height(application);
    auto* display = lv_obj_get_display(application);
    const uint32_t padding = std::max<int32_t>(0, (snapshot->header.w - width) / 2);
    if (!CopySurfacePreview(snapshot, bounds.x1, bounds.y1, width, height, padding,
                            lv_display_get_horizontal_resolution(display),
                            lv_display_get_vertical_resolution(display))) {
        lv_draw_buf_destroy(snapshot);
        return nullptr;
    }
    return snapshot;
}

bool DeveloperGet(void* context, pxsys_reference_performance_option_t option) {
    const auto* board = static_cast<const pxa_board_port_t*>(context);
    if (option == PXSYS_REFERENCE_PXADB)
        return pxadb::IsRunning();
    if (option == PXSYS_REFERENCE_PXADB_LAN)
        return pxadb::IsLanEnabled();
    return board != nullptr && board->performance_get != nullptr &&
           board->performance_get(board->context, option);
}

bool DeveloperSet(void* context, pxsys_reference_performance_option_t option,
                  bool enabled) {
    const auto* board = static_cast<const pxa_board_port_t*>(context);
    if (option == PXSYS_REFERENCE_PXADB) {
        return pxadb::SetEnabled(enabled) &&
               pxa_board_performance_set(option, enabled);
    }
    if (option == PXSYS_REFERENCE_PXADB_LAN)
        return pxadb::SetLanEnabled(enabled);
    return board != nullptr && board->performance_set != nullptr &&
           board->performance_set(board->context, option, enabled);
}

// The settings page polls on its own UI thread. Keep a single immutable
// snapshot alive for Network Details while another client refreshes the radio.
uint32_t g_wifi_scan_ticket;
pxa_wifi::Snapshot g_wifi_scan_results;

void StartWifiScan(void*) {
    g_wifi_scan_ticket = pxa_wifi::Manager::GetInstance().RequestScan(true, true);
}
void OpenWifiScan(void*) {
    g_wifi_scan_ticket = pxa_wifi::Manager::GetInstance().RequestScan(false, true);
}

const char* WifiSecurity(wifi_auth_mode_t auth) {
    switch (auth) {
        case WIFI_AUTH_OPEN: return "Open";
        case WIFI_AUTH_WEP: return "WEP";
        case WIFI_AUTH_WPA_PSK: return "WPA-Personal";
        case WIFI_AUTH_WPA2_PSK: return "WPA2-Personal";
        case WIFI_AUTH_WPA_WPA2_PSK: return "WPA/WPA2-Personal";
        case WIFI_AUTH_WPA3_PSK: return "WPA3-Personal";
        case WIFI_AUTH_WPA2_WPA3_PSK: return "WPA2/WPA3-Personal";
        case WIFI_AUTH_WPA_ENTERPRISE: return "WPA-Enterprise";
        case WIFI_AUTH_WPA2_ENTERPRISE: return "WPA2-Enterprise";
        case WIFI_AUTH_WPA3_ENTERPRISE: return "WPA3-Enterprise";
        case WIFI_AUTH_WPA2_WPA3_ENTERPRISE: return "WPA2/WPA3-Enterprise";
        case WIFI_AUTH_WPA3_ENT_192: return "WPA3-Enterprise 192-bit";
        case WIFI_AUTH_OWE: return "OWE";
        case WIFI_AUTH_WAPI_PSK: return "WAPI-PSK";
        case WIFI_AUTH_DPP: return "DPP";
        default: return "";
    }
}

size_t ScanWifi(void*, pxsys_reference_wifi_network_t* networks,
                size_t capacity) {
    const auto result = pxa_wifi::Manager::GetInstance().ReadScan(g_wifi_scan_ticket, g_wifi_scan_results);
    if (result == pxa_wifi::ScanStatus::Waiting) return PXSYS_REFERENCE_WIFI_SCANNING;
    if (result != pxa_wifi::ScanStatus::Ready) return PXSYS_REFERENCE_WIFI_SCAN_FAILED;
    if (!networks) return 0;
    size_t count = 0;
    // The driver returns strongest first. Location keeps all BSSIDs, while
    // settings displays just one row for each network.
    for (size_t i = 0; i < g_wifi_scan_results->count && count < capacity; ++i) {
        const auto& ap = g_wifi_scan_results->rows[i];
        size_t j = 0;
        while (j < count && std::strcmp(networks[j].ssid, ap.ssid)) ++j;
        if (j != count) continue;
        auto& row = networks[count++];
        std::snprintf(row.ssid, sizeof(row.ssid), "%s", ap.ssid);
        row.rssi = ap.rssi;
        row.secured = ap.authmode == WIFI_AUTH_OPEN ? 0 : *WifiSecurity(ap.authmode) ? 1 : 2;
    }
    return count;
}

bool ConnectWifi(void*, const char* ssid, const char* password) {
    return ssid != nullptr && pxa_wifi::Manager::GetInstance().Connect(
        ssid, password != nullptr ? password : "");
}

bool ConnectSavedWifi(void*, const char* ssid) {
    return ssid != nullptr && pxa_wifi::Manager::GetInstance().ConnectSaved(ssid);
}

bool CurrentWifi(void*, char* ssid, size_t capacity) {
    if (!ssid || !capacity) return false;
    ssid[0] = 0;
    pxa_wifi::ConnectedAp ap;
    if (!pxa_wifi::Manager::GetInstance().GetConnectedAccessPoint(&ap)) return false;
    std::snprintf(ssid, capacity, "%.*s", 32, reinterpret_cast<const char*>(ap.record.ssid));
    return *ssid != 0;
}

pxsys_reference_wifi_failure_reason_t WifiFailureReason(const pxa_wifi::JoinFailure& failure) {
    using Cause = pxa_wifi::JoinFailure::Cause;
    switch (failure.cause) {
        case Cause::None: return PXSYS_WIFI_FAILURE_NONE;
        case Cause::AssociationTimeout: return PXSYS_WIFI_FAILURE_TIMEOUT;
        case Cause::DhcpTimeout: return PXSYS_WIFI_FAILURE_DHCP;
        case Cause::SwitchFailed: return PXSYS_WIFI_FAILURE_SWITCH;
        case Cause::CredentialsMissing: return PXSYS_WIFI_FAILURE_CREDENTIALS;
        case Cause::ConfigureFailed:
            return failure.code == ESP_ERR_WIFI_PASSWORD ? PXSYS_WIFI_FAILURE_AUTH : PXSYS_WIFI_FAILURE_CONFIGURE;
        case Cause::StartFailed: return PXSYS_WIFI_FAILURE_START;
        case Cause::Disconnected: break;
    }
    switch (failure.code) {
        case WIFI_REASON_AUTH_FAIL:
        case WIFI_REASON_802_1X_AUTH_FAILED: return PXSYS_WIFI_FAILURE_AUTH;
        case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
        case WIFI_REASON_HANDSHAKE_TIMEOUT: return PXSYS_WIFI_FAILURE_HANDSHAKE;
        case WIFI_REASON_NO_AP_FOUND: return PXSYS_WIFI_FAILURE_NOT_FOUND;
        case WIFI_REASON_NO_AP_FOUND_IN_RSSI_THRESHOLD: return PXSYS_WIFI_FAILURE_WEAK_SIGNAL;
        case WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY:
        case WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD:
        case WIFI_REASON_CIPHER_SUITE_REJECTED: return PXSYS_WIFI_FAILURE_SECURITY;
        case WIFI_REASON_ASSOC_TOOMANY: return PXSYS_WIFI_FAILURE_AP_FULL;
        case WIFI_REASON_ASSOC_FAIL: return PXSYS_WIFI_FAILURE_ASSOCIATION;
        case WIFI_REASON_BEACON_TIMEOUT:
        case WIFI_REASON_AUTH_EXPIRE: return PXSYS_WIFI_FAILURE_TIMEOUT;
        default: return PXSYS_WIFI_FAILURE_OTHER;
    }
}

bool WifiJoinStatus(void*, char* target, size_t capacity, pxsys_reference_wifi_failure_t* out) {
    pxa_wifi::JoinFailure failure;
    if (!pxa_wifi::Manager::GetInstance().ReadJoinTarget(target, capacity, &failure)) return false;
    out->reason = WifiFailureReason(failure);
    out->driver_code = failure.code;
    std::snprintf(out->ssid, sizeof(out->ssid), "%s", failure.ssid);
    return true;
}

bool WifiDetails(void*, const char* ssid, pxsys_reference_wifi_details_t* out) {
    if (out == nullptr) return false;
    *out = {};
    wifi_auth_mode_t auth;
    bool used_password = false;
    if (ssid == nullptr) {
        pxa_wifi::ConnectedAp current;
        if (!pxa_wifi::Manager::GetInstance().GetConnectedAccessPoint(&current)) return false;
        const auto& ap = current.record;
        out->bssid_from_scan = current.bssid_from_scan;
        used_password = current.used_password;
        std::snprintf(out->ssid, sizeof(out->ssid), "%.*s", 32, reinterpret_cast<const char*>(ap.ssid));
        std::memcpy(out->bssid, ap.bssid, sizeof(out->bssid));
        out->channel = ap.primary;
        out->rssi = ap.rssi;
        auth = ap.authmode;
        esp_netif_ip_info_t ip = {};
        auto* netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
        if (netif && esp_netif_get_ip_info(netif, &ip) == ESP_OK && ip.ip.addr != 0)
            esp_ip4addr_ntoa(&ip.ip, out->ipv4, sizeof(out->ipv4));
    } else {
        if (!g_wifi_scan_results) return false;
        const auto* begin = g_wifi_scan_results->rows;
        const auto* end = begin + g_wifi_scan_results->count;
        const auto* found = std::find_if(begin, end,
            [ssid](const auto& ap) { return std::strcmp(ap.ssid, ssid) == 0; });
        if (found == end) return false;
        std::snprintf(out->ssid, sizeof(out->ssid), "%s", found->ssid);
        std::memcpy(out->bssid, found->bssid, sizeof(out->bssid));
        out->channel = found->channel;
        out->rssi = found->rssi;
        auth = found->authmode;
    }
    const char* security = WifiSecurity(auth);
    std::snprintf(out->security, sizeof(out->security), "%s", !*security && used_password ? "Secured" : security);
    return true;
}

size_t ListSavedWifi(void*, pxsys_reference_wifi_saved_t* networks,
                     size_t capacity) {
    auto& manager = pxa_wifi::Manager::GetInstance();
    if (!networks) return manager.SavedNames(nullptr, 0);
    pxa_wifi::Manager::Name saved[pxa_wifi::Manager::max_saved];
    const size_t count = manager.SavedNames(saved, std::min(capacity, std::size(saved)));
    for (size_t i = 0; i < count; ++i)
        std::snprintf(networks[i].ssid, sizeof(networks[i].ssid), "%.32s", saved[i]);
    return count;
}

bool ForgetSavedWifi(void*, const char* ssid) {
    return pxa_wifi::Manager::GetInstance().Forget(ssid);
}

pxa_status_t PrimaryVolumeSpace(void*,const char*,uint64_t* total,uint64_t* free_bytes,uint8_t* known) {
    size_t capacity=0,used=0;
    *known=0;
    if(esp_littlefs_info(CONFIG_PXA_STORAGE_PARTITION_LABEL,&capacity,&used)!=ESP_OK || used>capacity)
        return PXA_STATUS_IO_ERROR;
    *total=capacity;*free_bytes=capacity-used;
    *known=PXA_VOLUME_TOTAL_KNOWN|PXA_VOLUME_FREE_KNOWN;
    return PXA_STATUS_OK;
}

void RegisterPrimaryVolume() {
    uint8_t physical_id[32]={};
    const auto* partition=esp_partition_find_first(ESP_PARTITION_TYPE_DATA,
        ESP_PARTITION_SUBTYPE_DATA_LITTLEFS,CONFIG_PXA_STORAGE_PARTITION_LABEL);
    if(!partition || !partition->erase_size)return;
    if(esp_efuse_mac_get_default(physical_id)!=ESP_OK) {
        ESP_LOGW(kTag,"Primary volume device identity unavailable");return;
    }
    std::memcpy(physical_id+6,"onboard-spi-flash",16);
    pxa_esp_storage_volume_config_t config={};
    config.struct_size=sizeof(config);config.mount_path=CONFIG_PXA_MOUNT_POINT;
    config.name="Internal storage";config.device_identity=physical_id;
    config.device_identity_bytes=sizeof(physical_id);
    config.capabilities=PXA_VOLUME_READ|PXA_VOLUME_WRITE|PXA_VOLUME_RANDOM_READ|
        PXA_VOLUME_INSTALLABLE|PXA_VOLUME_PRIVATE_NATIVE;
    config.max_file_bytes=INT32_MAX;config.allocation_unit=partition->erase_size;
    config.link_free=1;config.query_space=PrimaryVolumeSpace;
    // LittleFS returns its mounted geometry directly when used_bytes is null.
    // Counting used blocks walks the filesystem, so leave that to query_space.
    size_t capacity = 0;
    if (esp_littlefs_info(CONFIG_PXA_STORAGE_PARTITION_LABEL, &capacity, nullptr) == ESP_OK) {
        config.total_bytes = capacity;
        config.space_known = PXA_VOLUME_TOTAL_KNOWN;
    }
    uint64_t epoch=0;
    const auto status=pxa_esp_storage_register_volume_cached(&config,&epoch);
    if(status!=PXA_STATUS_OK)
        ESP_LOGW(kTag,"Primary volume registration: %ld; existing storage is preserved",long(status));
}

#if defined(CONFIG_PXA_STORAGE_GROW_ON_MOUNT) && defined(CONFIG_PXA_STORAGE_FORMAT_IF_MOUNT_FAILED)
bool IsErasedPxaPartition(const esp_partition_t* partition) {
    uint8_t bytes[1024];
    const size_t partition_size = partition->size;
    for (size_t offset = 0; offset < partition_size; offset += sizeof(bytes)) {
        const size_t length = std::min(sizeof(bytes), partition_size - offset);
        if (esp_partition_read_raw(partition, offset, bytes, length) != ESP_OK ||
            !std::all_of(bytes, bytes + length, [](uint8_t value) { return value == 0xff; })) {
            return false;
        }
    }
    return true;
}
#endif

bool MountPxaStorage() {
    /* App homes are discovered on registered volumes. An internal filesystem
     * is optional; a board may provide only SD or another storage device. */
    const auto* partition = CONFIG_PXA_STORAGE_PARTITION_LABEL[0] == '\0' ? nullptr :
        esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_LITTLEFS,
                                 CONFIG_PXA_STORAGE_PARTITION_LABEL);
    if (partition == nullptr) {
        ESP_LOGI(kTag,"No internal PXA data partition; using board storage volumes");
        return true;
    }
#ifdef CONFIG_PXA_STORAGE_FORMAT_IF_MOUNT_FAILED
    constexpr bool format_if_mount_failed =
        CONFIG_PXA_STORAGE_FORMAT_IF_MOUNT_FAILED;
#else
    constexpr bool format_if_mount_failed = false;
#endif
#ifdef CONFIG_PXA_STORAGE_GROW_ON_MOUNT
    constexpr bool grow_on_mount = true;
#else
    constexpr bool grow_on_mount = false;
#endif
    esp_vfs_littlefs_conf_t config = {
        .base_path = CONFIG_PXA_MOUNT_POINT,
        .partition_label = CONFIG_PXA_STORAGE_PARTITION_LABEL,
        .partition = nullptr,
        .format_if_mount_failed = format_if_mount_failed && !grow_on_mount,
        .read_only = false,
        .dont_mount = false,
        .grow_on_mount = grow_on_mount,
    };
    esp_err_t result = esp_vfs_littlefs_register(&config);
#if defined(CONFIG_PXA_STORAGE_GROW_ON_MOUNT) && defined(CONFIG_PXA_STORAGE_FORMAT_IF_MOUNT_FAILED)
    if (result == ESP_FAIL && IsErasedPxaPartition(partition)) {
        config.format_if_mount_failed = true;
        result = esp_vfs_littlefs_register(&config);
    }
#endif
    if (result == ESP_OK || (result == ESP_ERR_INVALID_STATE &&
                            esp_littlefs_mounted(CONFIG_PXA_STORAGE_PARTITION_LABEL))) {
        RegisterPrimaryVolume();
        return true;
    }
    ESP_LOGW(kTag, "Cannot mount PXA storage '%s' at '%s': %s",
             CONFIG_PXA_STORAGE_PARTITION_LABEL, CONFIG_PXA_MOUNT_POINT,
             esp_err_to_name(result));
    /* Preserve a damaged/full internal filesystem. External volumes and the
     * storage-independent recovery UI must still get a chance to start. */
    return true;
}

void ShowStartupRecovery(const pxa_board_port_t* board) {
    // Recovery must work without the package store, external fonts or a
    // running Host. Do not format storage or change the user's diagnostics
    // preference: USB recovery is enabled only for this failed boot.
    if (board->configure_diagnostics != nullptr)
        (void)board->configure_diagnostics(board->context);
    const esp_err_t debug_result = pxadb::Start();
    if (debug_result != ESP_OK)
        ESP_LOGE(kTag, "Recovery PXADB startup failed: %s",
                 esp_err_to_name(debug_result));

    const bool locked = board->lock_display != nullptr
        ? board->lock_display(board->context, 2000) : lvgl_port_lock(2000);
    if (!locked) return;
    lv_lock();
    lv_display_t* display = board->display(board->context);
    if (display != nullptr) {
        lv_obj_t* screen = lv_display_get_screen_active(display);
        lv_obj_set_style_bg_color(screen, lv_color_hex(0x121820), 0);
        lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, 0);
        lv_obj_t* message = lv_label_create(screen);
        lv_obj_set_width(message,
            lv_display_get_horizontal_resolution(display) * 3 / 4);
        lv_obj_set_style_text_font(message, LV_FONT_DEFAULT, 0);
        lv_obj_set_style_text_color(message, lv_color_white(), 0);
        lv_obj_set_style_text_align(message, LV_TEXT_ALIGN_CENTER, 0);
        lv_label_set_text(message,
            "Startup recovery\n\n"
            "System could not start.\n"
            "Storage may be full.\n\n"
            "Use PXADB to free space,\n"
            "then restart.\n\n"
            "Your files are preserved.");
        lv_obj_center(message);
    }
    lv_unlock();
    if (board->unlock_display != nullptr)
        board->unlock_display(board->context);
    else
        lvgl_port_unlock();
    if (board->show_initial_frame != nullptr)
        board->show_initial_frame(board->context);
    ESP_LOGW(kTag, "Startup recovery active; storage has not been erased");
}

bool ResolveAppMetadata(void* context, const pxsys_app_descriptor_t* app,
                        const pxsys_locale_snapshot_t* locale,
                        pxsys_app_metadata_t* metadata) {
    return pxsys_esp_pxa_bridge_resolve_app_metadata(
        static_cast<pxsys_esp_pxa_bridge_t*>(context), app, locale, metadata);
}

bool ResolveAppIcon(void* context, const pxsys_app_descriptor_t* app,
                    pxsys_reference_lvgl_app_icon_t* output) {
    pxa_host_icon_t icon = {};
    if (output == nullptr || !pxsys_esp_pxa_bridge_resolve_app_icon(
                                 static_cast<pxsys_esp_pxa_bridge_t*>(context),
                                 app, &icon)) {
        return false;
    }
    output->source = icon.image_dsc;
    output->release = icon.release;
    output->release_context = icon.release_context;
    return output->source != nullptr;
}

void RefreshLauncherApps(void*) {
    lv_lock();
    if (g_reference_ui != nullptr)
        pxsys_reference_lvgl_refresh_apps(g_reference_ui);
    lv_unlock();
}

#if CONFIG_LV_USE_FREETYPE && !PXA_SYSTEM_UI_BITMAP_P4 && !PXA_SYSTEM_UI_BITMAP_GAMEKIT2
void WarmSettingsFont(lv_timer_t* timer) {
    static constexpr struct {
        const char* key;
        pxsys_typography_role_t role;
    } labels[] = {
        {"settings.title", PXSYS_TYPOGRAPHY_HEADLINE},
        {"settings.section.connections", PXSYS_TYPOGRAPHY_LABEL},
        {"settings.bluetooth", PXSYS_TYPOGRAPHY_BODY},
        {"settings.bluetooth.detail", PXSYS_TYPOGRAPHY_CAPTION},
        {"settings.section.personalization", PXSYS_TYPOGRAPHY_LABEL},
        {"settings.appearance", PXSYS_TYPOGRAPHY_BODY},
        {"settings.language", PXSYS_TYPOGRAPHY_BODY},
        {"input-method.title", PXSYS_TYPOGRAPHY_BODY},
        {"settings.section.device", PXSYS_TYPOGRAPHY_LABEL},
        {"settings.sound", PXSYS_TYPOGRAPHY_BODY},
    };
    auto& state = g_settings_font_warmup;
    if (lv_display_get_inactive_time(nullptr) < 500) return;
    pxsys_instance_ref_t current = {};
    pxsys_instance_snapshot_t snapshot = {};
    snapshot.struct_size = sizeof(snapshot);
    bool home = pxsys_task_manager_task(pxsys_standard_system_tasks(g_system), 0,
        &current, &snapshot) == PXSYS_STATUS_OK && snapshot.app &&
        snapshot.app->identity.app_id.size == sizeof("system.home") - 1 &&
        !std::memcmp(snapshot.app->identity.app_id.data, "system.home", sizeof("system.home") - 1);
    if ((!home && !pxsys_reference_lvgl_is_locked(g_reference_ui)) ||
        state.label == sizeof(labels) / sizeof(labels[0])) {
        ESP_LOGD(kTag, "Settings font warmup: %u glyphs", state.glyphs);
        lv_timer_delete(timer);
        g_settings_font_timer = nullptr;
        return;
    }
    const auto& label = labels[state.label];
    if (state.offset == 0) {
        pxsys_locale_snapshot_t locale = {};
        locale.struct_size = sizeof(locale);
        pxsys_string_t text = {};
        if (pxsys_locale_service_get(pxsys_standard_system_locale(g_system), &locale) != PXSYS_STATUS_OK ||
            pxsys_resource_resolve(pxsys_standard_system_resources(g_system), pxsys_string_from_cstr("system.ui"),
                pxsys_string_from_cstr(label.key), pxsys_string(locale.tag, locale.tag_size), &text) != PXSYS_STATUS_OK ||
            text.size >= sizeof(state.text)) {
            ++state.label;
            return;
        }
        std::memcpy(state.text, text.data, text.size);
        state.text[text.size] = 0;
    }
    const auto* font = g_typography_fonts[label.role];
    while (state.text[state.offset]) {
        uint32_t letter = lv_text_encoded_next(state.text, &state.offset);
        if (letter < 128 || !font) continue;
        // Only request a bitmap from our own FreeType font. A fallback font
        // may require caller-supplied draw storage. Release the cache pin
        // before returning control to LVGL; at most one glyph per idle tick.
        lv_font_glyph_dsc_t glyph = {};
        if (lv_font_get_glyph_dsc(font, &glyph, letter, 0) && glyph.resolved_font == font) {
            if (lv_font_get_glyph_bitmap(&glyph, nullptr)) ++state.glyphs;
            lv_font_glyph_release_draw_data(&glyph);
        }
        return;
    }
    state.offset = 0;
    ++state.label;
}
#endif

bool LoadLauncherOrder(void*, char* order, size_t capacity) {
    nvs_handle_t handle;
    size_t size = capacity;
    if (order == nullptr || capacity < 2 ||
        nvs_open("pxa_home", NVS_READONLY, &handle) != ESP_OK)
        return false;
    const esp_err_t status = nvs_get_blob(handle, "order", order, &size);
    nvs_close(handle);
    if (status != ESP_OK || size == 0 || size > capacity ||
        order[size - 1] != '\0')
        return false;
    return true;
}

void SaveLauncherOrder(void*, const char* order) {
    nvs_handle_t handle;
    if (order == nullptr ||
        nvs_open("pxa_home", NVS_READWRITE, &handle) != ESP_OK)
        return;
    if (nvs_set_blob(handle, "order", order, std::strlen(order) + 1) == ESP_OK)
        (void)nvs_commit(handle);
    nvs_close(handle);
}

const lv_font_t* LoadFont(const char* path, uint16_t size, lv_font_t** owned,
                          const lv_font_t* fallback) {
#if CONFIG_LV_USE_FREETYPE
    if (path != nullptr && path[0] != '\0') {
        *owned = lv_freetype_font_create(path,
            LV_FREETYPE_FONT_RENDER_MODE_BITMAP, size,
            LV_FREETYPE_FONT_STYLE_NORMAL);
    }
#else
    (void)path;
    (void)size;
#endif
    if (*owned == nullptr) {
        ESP_LOGW(kTag, "Font '%s' unavailable; using the built-in face",
                 path != nullptr ? path : "");
        return fallback;
    }
    ESP_LOGI(kTag, "Loaded font '%s' at %u px",
             path != nullptr ? path : "", static_cast<unsigned>(size));
    /* The CJK face covers text but not the Font Awesome private-use glyphs the
     * reference UI uses for icons; keep the built-in font as fallback. */
    (*owned)->fallback = fallback;
    return *owned;
}

#if CONFIG_PXSYS_REFERENCE_UI_BUILTIN_SETTINGS
void CopyText(char* destination, size_t capacity, const char* source) {
    size_t index = 0;
    if (capacity == 0) return;
    if (source != nullptr) {
        for (; index + 1 < capacity && source[index] != '\0'; ++index)
            destination[index] = source[index];
    }
    destination[index] = '\0';
}

void FillDeviceInfo(
    void*, char values[PXSYS_REFERENCE_DEVICE_FIELD_COUNT]
                      [PXSYS_REFERENCE_DEVICE_VALUE_MAX]) {
    const esp_app_desc_t* app = esp_app_get_description();
    if (app != nullptr) {
        std::snprintf(values[PXSYS_REFERENCE_DEVICE_FIRMWARE_NAME],
                      PXSYS_REFERENCE_DEVICE_VALUE_MAX, "%s",
                      app->project_name);
        std::snprintf(values[PXSYS_REFERENCE_DEVICE_FIRMWARE_VERSION],
                      PXSYS_REFERENCE_DEVICE_VALUE_MAX, "%s", app->version);
    }
    CopyText(values[PXSYS_REFERENCE_DEVICE_MODEL], PXSYS_REFERENCE_DEVICE_VALUE_MAX,
             PXA_DEVICE_BOARD_ID);
#if CONFIG_IDF_TARGET_ESP32P4
    constexpr const char* processor = "ESP32-P4";
#elif CONFIG_IDF_TARGET_ESP32S31
    constexpr const char* processor = "ESP32-S31";
#elif CONFIG_IDF_TARGET_ESP32S3
    constexpr const char* processor = "ESP32-S3";
#else
    constexpr const char* processor = CONFIG_IDF_TARGET;
#endif
    esp_chip_info_t chip = {};
    esp_chip_info(&chip);
    std::snprintf(values[PXSYS_REFERENCE_DEVICE_PROCESSOR],
                  PXSYS_REFERENCE_DEVICE_VALUE_MAX, "%s · %u cores · v%u.%u",
                  processor, static_cast<unsigned>(chip.cores),
                  static_cast<unsigned>(chip.revision / 100),
                  static_cast<unsigned>(chip.revision % 100));
    std::snprintf(values[PXSYS_REFERENCE_DEVICE_SYSTEM_VERSION],
                  PXSYS_REFERENCE_DEVICE_VALUE_MAX, "%s", PXA_VERSION_STRING);
    pxsys_display_profile_t display = {};
    display.struct_size = sizeof(display);
    if (pxsys_display_service_get(pxsys_standard_system_display(g_system), &display) == PXSYS_STATUS_OK) {
        std::snprintf(values[PXSYS_REFERENCE_DEVICE_DISPLAY],
                      PXSYS_REFERENCE_DEVICE_VALUE_MAX, "%lu × %lu · %u dpi",
                      static_cast<unsigned long>(display.width),
                      static_cast<unsigned long>(display.height),
                      static_cast<unsigned>(display.density_dpi));
    }
    const size_t sram_kib = heap_caps_get_total_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) / 1024u;
    const size_t psram = heap_caps_get_total_size(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    auto& memory = values[PXSYS_REFERENCE_DEVICE_MEMORY];
    if (psram != 0) {
        std::snprintf(memory, sizeof(memory), "%zu KiB SRAM · %.1f MiB PSRAM",
                      sram_kib, static_cast<double>(psram) / (1024.0 * 1024.0));
    } else {
        std::snprintf(memory, sizeof(memory), "%zu KiB SRAM", sram_kib);
    }

    // The cached snapshot avoids a FAT scan on the LVGL thread when the page opens.
    pxa_volume_info_t volumes[PXA_ESP_STORAGE_MAX_VOLUMES];
    const size_t count = pxa_esp_storage_volumes(volumes, PXA_ESP_STORAGE_MAX_VOLUMES);
    for (size_t i = 0; i < count; ++i) {
        const auto& volume = volumes[i];
        if (volume.state != PXA_VOLUME_READY || volume.ambiguous ||
            !(volume.space_known & PXA_VOLUME_TOTAL_KNOWN) || !volume.total_bytes)
            continue;
        auto& storage = values[(volume.capabilities & PXA_VOLUME_REMOVABLE)
            ? PXSYS_REFERENCE_DEVICE_REMOVABLE_STORAGE : PXSYS_REFERENCE_DEVICE_STORAGE];
        if (storage[0] != '\0') continue;
        constexpr uint64_t mib = 1024u * 1024u;
        constexpr uint64_t gib = 1024u * mib;
        const bool large = volume.total_bytes >= gib;
        const double unit = large ? gib : mib;
        const char* suffix = large ? "GiB" : "MiB";
        if ((volume.space_known & PXA_VOLUME_FREE_KNOWN) && volume.free_bytes <= volume.total_bytes) {
            std::snprintf(storage, sizeof(storage), "%.1f / %.1f %s",
                          (volume.total_bytes - volume.free_bytes) / unit,
                          volume.total_bytes / unit, suffix);
        } else {
            std::snprintf(storage, sizeof(storage), "%.1f %s", volume.total_bytes / unit, suffix);
        }
    }
}

void ListInputMethods(void*, pxsys_reference_input_method_emit_fn emit, void* context) {
    char selected[PXA_HOST_PACKAGE_ID_MAX]={};
    pxa_host_selected_input_method(selected,sizeof(selected));
    constexpr char builtin[]="系统键盘";
    emit(context,"",pxsys_string_t{builtin,sizeof(builtin)-1},!*selected);
    const auto count=pxa_host_list_input_methods(nullptr,0);
    auto* items=static_cast<pxa_host_input_method_info_t*>(std::calloc(count,sizeof(pxa_host_input_method_info_t)));
    if (!items) return;
    const auto listed=pxa_host_list_input_methods(items,count);
    for (size_t i=0;i<listed;++i)
        emit(context,items[i].identity,pxsys_string_t{items[i].name,std::strlen(items[i].name)},
             std::strcmp(selected,items[i].identity)==0);
    std::free(items);
}

void CopyManagedApp(void* context, const pxa_host_package_info_t* info) {
    auto& next = *static_cast<pxsys_reference_managed_app_t**>(context);
    pxsys_reference_managed_app_t* app = next++;
    std::memset(app, 0, sizeof(*app));
    std::snprintf(app->identity, sizeof(app->identity), "%s", info->id);
    std::snprintf(app->version, sizeof(app->version), "%s", info->version);
    app->built_in = info->built_in ? 1 : 0;
    app->installed = info->installed ? 1 : 0;
    app->enabled = info->enabled ? 1 : 0;
    app->has_private_data = info->has_private_data ? 1 : 0;
    app->active = info->active ? 1 : 0;
    app->movable = info->movable ? 1 : 0;
    app->resources_movable = info->resources_movable ? 1 : 0;
    app->legacy_storage = info->legacy_storage ? 1 : 0;
    app->archived = info->archived ? 1 : 0;
    app->package_bytes = info->package_bytes;
    CopyText(app->name, sizeof(app->name), info->name[0] ? info->name : info->app_id);
}

size_t ListManagedApps(void* context, pxsys_reference_managed_app_t* apps,
                       size_t capacity, pxsys_reference_app_filter_t filter) {
    const bool input_methods = filter == PXSYS_REFERENCE_APPS_INPUT_METHODS;
    if (!apps)
        return input_methods ? pxa_host_list_input_method_packages(nullptr, 0) : pxa_host_package_count();
    auto* next = apps;
    const size_t listed = pxa_host_visit_packages(input_methods, capacity, CopyManagedApp, &next);
    /* Localization may read a manifest on a locale change. Resolve names
     * after the visitor has released the package store's metadata lock. */
    pxsys_locale_snapshot_t locale = {};
    locale.struct_size = sizeof(locale);
    if (!g_system || pxsys_locale_service_get(pxsys_standard_system_locale(g_system), &locale) != PXSYS_STATUS_OK)
        return listed;
    for (size_t i = 0; i < listed; ++i) {
        pxsys_app_descriptor_t descriptor = {};
        pxsys_app_metadata_t metadata = {};
        if (pxsys_app_identity_parse(pxsys_string_from_cstr(apps[i].identity), &descriptor.identity) &&
            ResolveAppMetadata(context, &descriptor, &locale, &metadata) && metadata.display_name.size)
            CopyText(apps[i].name, sizeof(apps[i].name), metadata.display_name.data);
    }
    return listed;
}

bool ManageApp(void*, const char* identity,
               pxsys_reference_app_action_t action) {
    if (identity == nullptr || identity[0] == '\0') return false;
    pxa_host_app_action_t mapped;
    switch (action) {
        case PXSYS_REFERENCE_APP_ACTION_MOVE:
            return pxa_host_request_move_package(identity);
        case PXSYS_REFERENCE_APP_ACTION_MOVE_RESOURCES:
            return pxa_host_request_move_resources(identity);
        case PXSYS_REFERENCE_APP_ACTION_ENABLE:
            mapped = PXA_HOST_APP_ACTION_ENABLE;
            break;
        case PXSYS_REFERENCE_APP_ACTION_DISABLE:
            mapped = PXA_HOST_APP_ACTION_DISABLE;
            break;
        case PXSYS_REFERENCE_APP_ACTION_CLEAR_DATA:
            mapped = PXA_HOST_APP_ACTION_CLEAR_DATA;
            break;
        case PXSYS_REFERENCE_APP_ACTION_UNINSTALL:
            mapped = PXA_HOST_APP_ACTION_UNINSTALL;
            break;
        default:
            return false;
    }
    return pxa_host_manage_app(mapped, identity);
}

static_assert(PXA_HOST_PERMISSION_TEXT_MAX <=
                  PXSYS_REFERENCE_APP_PERMISSION_TEXT_MAX,
              "PXA host permission text must fit the reference UI buffers");

size_t ListAppPermissions(void*, const char* identity,
                          pxsys_reference_app_permission_t* permissions,
                          size_t capacity) {
    /* The host fills a whole list per call; the LVGL thread calls this once
     * per detail-dialog rebuild, so one scratch buffer is enough. */
    EXT_RAM_BSS_ATTR static pxa_host_app_permission_t host_permissions[
        PXSYS_REFERENCE_APP_PERMISSION_MAX];
    size_t count;
    size_t index;
    if (identity == nullptr || identity[0] == '\0') return 0;
    if (permissions == nullptr)
        return pxa_host_list_app_permissions(identity, nullptr, 0);
    if (capacity > PXSYS_REFERENCE_APP_PERMISSION_MAX)
        capacity = PXSYS_REFERENCE_APP_PERMISSION_MAX;
    if (capacity == 0) return 0;
    count = pxa_host_list_app_permissions(identity, host_permissions, capacity);
    for (index = 0; index < count; ++index) {
        CopyText(permissions[index].name, sizeof(permissions[index].name),
                 host_permissions[index].name);
        CopyText(permissions[index].scope, sizeof(permissions[index].scope),
                 host_permissions[index].scope);
        permissions[index].required =
            host_permissions[index].required ? 1 : 0;
        permissions[index].granted = host_permissions[index].granted ? 1 : 0;
    }
    return count;
}

bool SetAppPermission(void*, const char* identity, size_t permission_index,
                      bool granted) {
    if (identity == nullptr || identity[0] == '\0') return false;
    return pxa_host_set_app_permission(identity, permission_index, granted);
}

bool BuildAbsolutePath(const char* logical, char* output, size_t capacity) {
    if (logical == nullptr || (logical[0] != '/' && logical[0] != '\0'))
        return false;
    constexpr size_t root_length = sizeof(CONFIG_PXA_MOUNT_POINT) - 1;
    if (capacity <= root_length) return false;
    std::memcpy(output, CONFIG_PXA_MOUNT_POINT, root_length);
    size_t written = root_length;
    for (const char* part = logical; *part != '\0';) {
        while (*part == '/') ++part;
        if (*part == '\0') break;
        const char* end = std::strchr(part, '/');
        const size_t length = end == nullptr ? std::strlen(part)
                                             : static_cast<size_t>(end - part);
        if ((length == 1 && part[0] == '.') ||
            (length == 2 && part[0] == '.' && part[1] == '.') ||
            std::memchr(part, '\\', length) != nullptr ||
            capacity - written <= length + 1)
            return false;
        output[written++] = '/';
        std::memcpy(output + written, part, length);
        written += length;
        part += length;
    }
    output[written] = '\0';
    return true;
}

struct FileManagerVolume {
    char path[PXA_ESP_STORAGE_PATH_BYTES];
    char name[PXA_VOLUME_NAME_BYTES];
};

size_t FileManagerVolumes(FileManagerVolume* mounts) {
    pxa_volume_info_t volumes[PXA_ESP_STORAGE_MAX_VOLUMES];
    const size_t count = pxa_esp_storage_volumes(volumes, PXA_ESP_STORAGE_MAX_VOLUMES);
    size_t selected = 0;
    for (size_t i = 0; i < count; ++i) {
        if (!(volumes[i].capabilities & PXA_VOLUME_READ) ||
            pxa_esp_storage_volume_path(volumes[i].mount_epoch, mounts[selected].path,
                                        sizeof(mounts[selected].path)) != PXA_STATUS_OK)
            continue;
        CopyText(mounts[selected].name, sizeof(mounts[selected].name), volumes[i].name);
        ++selected;
    }
    return selected;
}

bool IsFileManagerMountOrAncestor(const char* path, const FileManagerVolume* mounts,
                                  size_t count) {
    if (std::strcmp(path, CONFIG_PXA_MOUNT_POINT) == 0) return true;
    const size_t length = std::strlen(path);
    for (size_t i = 0; i < count; ++i) {
        const char* mount = mounts[i].path;
        if (std::strncmp(mount, path, length) == 0 &&
            (mount[length] == '\0' || mount[length] == '/')) return true;
    }
    return false;
}

size_t ListFiles(void*, const char* path, pxsys_reference_file_entry_t* entries,
                 size_t capacity) {
    char absolute[PXSYS_REFERENCE_FILE_PATH_MAX + 64];
    if (!BuildAbsolutePath(path, absolute, sizeof(absolute)))
        return PXSYS_REFERENCE_FILE_LIST_ERROR;
    constexpr size_t root_length = sizeof(CONFIG_PXA_MOUNT_POINT) - 1;
    const size_t parent_length = std::strlen(absolute);
    FileManagerVolume mounts[PXA_ESP_STORAGE_MAX_VOLUMES];
    const size_t mount_count = FileManagerVolumes(mounts);
    size_t count = 0;
    const char* mounted_children[PXA_ESP_STORAGE_MAX_VOLUMES];
    size_t child_mount_count = 0;
    /* The parent VFS may contain no directory entry for a mounted child. */
    for (size_t i = 0; i < mount_count; ++i) {
        const char* mount = mounts[i].path;
        if (std::strncmp(mount, absolute, parent_length) != 0 ||
            mount[parent_length] != '/') continue;
        const char* name = mount + parent_length + 1;
        if (*name == '\0' || std::strchr(name, '/') != nullptr) continue;
        if (entries != nullptr && count == capacity) return count;
        mounted_children[child_mount_count++] = name;
        if (entries != nullptr) {
            auto& entry = entries[count];
            entry = {};
            CopyText(entry.name, sizeof(entry.name),
                     mounts[i].name[0] ? mounts[i].name : name);
            CopyText(entry.path, sizeof(entry.path), mount + root_length);
            entry.is_directory = 1;
            entry.is_mount = 1;
        }
        ++count;
    }

    DIR* directory = opendir(absolute);
    if (directory == nullptr)
        return count ? count : PXSYS_REFERENCE_FILE_LIST_ERROR;
    while (entries == nullptr || count < capacity) {
        errno = 0;
        const dirent* item = readdir(directory);
        if (item == nullptr) {
            if (errno != 0 && count == 0) count = PXSYS_REFERENCE_FILE_LIST_ERROR;
            break;
        }
        if (std::strcmp(item->d_name, ".") == 0 ||
            std::strcmp(item->d_name, "..") == 0 ||
            std::strchr(item->d_name, '\\') != nullptr)
            continue;
        if (std::any_of(mounted_children, mounted_children + child_mount_count,
                        [item](const char* name) {
                            return std::strcmp(item->d_name, name) == 0;
                        })) continue;
        if (entries != nullptr) {
            pxsys_reference_file_entry_t* entry = &entries[count];
            std::memset(entry, 0, sizeof(*entry));
            const size_t length = std::strlen(item->d_name);
            const size_t end = parent_length + 1 + length;
            if (length >= sizeof(entry->name) || end >= sizeof(absolute) ||
                end - root_length >= sizeof(entry->path)) continue;
            absolute[parent_length] = '/';
            std::memcpy(absolute + parent_length + 1, item->d_name, length + 1);
            std::memcpy(entry->path, absolute + root_length, end - root_length + 1);
            std::memcpy(entry->name, item->d_name, length + 1);
            if (item->d_type == DT_DIR) {
                entry->is_directory = 1;
                ++count;
                continue;
            }
            struct stat info = {};
            if (stat(absolute, &info) == 0) {
                entry->is_directory = S_ISDIR(info.st_mode) ? 1 : 0;
                entry->size = static_cast<uint64_t>(info.st_size);
                entry->modified_unix_seconds =
                    info.st_mtime > 0 ? static_cast<uint64_t>(info.st_mtime) : 0;
            }
        }
        ++count;
    }
    closedir(directory);
    return count;
}

uint64_t FileModified(void*, const char* path) {
    char absolute[PXSYS_REFERENCE_FILE_PATH_MAX + 64];
    struct stat info = {};
    if (!BuildAbsolutePath(path, absolute, sizeof(absolute)) || stat(absolute, &info) != 0 ||
        info.st_mtime <= 0) return 0;
    return static_cast<uint64_t>(info.st_mtime);
}

bool RemoveTree(const char* absolute) {
    struct stat info = {};
    if (stat(absolute, &info) != 0) return false;
    if (!S_ISDIR(info.st_mode)) return remove(absolute) == 0;
    struct Frame { std::string path; DIR* directory; };
    std::vector<Frame> stack;
    DIR* directory = opendir(absolute);
    if (directory == nullptr) return false;
    stack.push_back({absolute, directory});
    bool ok = true;
    while (ok && !stack.empty()) {
        Frame& frame = stack.back();
        errno = 0;
        struct dirent* item = readdir(frame.directory);
        if (item == nullptr) {
            if (errno != 0) { ok = false; break; }
            const std::string path = frame.path;
            closedir(frame.directory);
            stack.pop_back();
            ok = rmdir(path.c_str()) == 0;
            continue;
        }
        if (std::strcmp(item->d_name, ".") == 0 ||
            std::strcmp(item->d_name, "..") == 0) continue;
        const std::string child = frame.path + "/" + item->d_name;
        if (stat(child.c_str(), &info) != 0) { ok = false; break; }
        if (S_ISDIR(info.st_mode)) {
            DIR* nested = opendir(child.c_str());
            if (nested == nullptr) { ok = false; break; }
            stack.push_back({child, nested});
        } else {
            ok = remove(child.c_str()) == 0;
        }
    }
    for (Frame& frame : stack) closedir(frame.directory);
    return ok;
}

bool CopyFile(const char* source, const char* destination) {
    int input = open(source, O_RDONLY);
    if (input < 0) return false;
    int output = open(destination, O_WRONLY | O_CREAT | O_EXCL, 0664);
    if (output < 0) {
        close(input);
        return false;
    }
    char buffer[2048];
    bool ok = true;
    for (;;) {
        const ssize_t count = read(input, buffer, sizeof(buffer));
        if (count < 0 && errno == EINTR) continue;
        if (count < 0) { ok = false; break; }
        if (count == 0) break;
        ssize_t offset = 0;
        while (offset < count) {
            const ssize_t written = write(output, buffer + offset,
                                          static_cast<size_t>(count - offset));
            if (written < 0 && errno == EINTR) continue;
            if (written <= 0) { ok = false; break; }
            offset += written;
        }
        if (!ok) break;
    }
    if (close(output) != 0) ok = false;
    close(input);
    if (!ok) (void)remove(destination);
    return ok;
}

bool CopyTree(const char* source, const char* destination) {
    struct stat info = {};
    if (stat(source, &info) != 0) return false;
    if (!S_ISDIR(info.st_mode)) return CopyFile(source, destination);
    if (mkdir(destination, 0775) != 0) return false;
    struct Frame { std::string source; std::string destination; DIR* directory; };
    std::vector<Frame> stack;
    DIR* directory = opendir(source);
    if (directory == nullptr) {
        (void)rmdir(destination);
        return false;
    }
    stack.push_back({source, destination, directory});
    bool ok = true;
    while (ok && !stack.empty()) {
        Frame& frame = stack.back();
        errno = 0;
        struct dirent* item = readdir(frame.directory);
        if (item == nullptr) {
            if (errno != 0) { ok = false; break; }
            closedir(frame.directory);
            stack.pop_back();
            continue;
        }
        if (std::strcmp(item->d_name, ".") == 0 ||
            std::strcmp(item->d_name, "..") == 0) continue;
        const std::string child_source = frame.source + "/" + item->d_name;
        const std::string child_destination = frame.destination + "/" +
                                              item->d_name;
        if (stat(child_source.c_str(), &info) != 0) { ok = false; break; }
        if (S_ISDIR(info.st_mode)) {
            if (mkdir(child_destination.c_str(), 0775) != 0) {
                ok = false;
                break;
            }
            DIR* nested = opendir(child_source.c_str());
            if (nested == nullptr) { ok = false; break; }
            stack.push_back({child_source, child_destination, nested});
        } else {
            ok = CopyFile(child_source.c_str(), child_destination.c_str());
        }
    }
    for (Frame& frame : stack) closedir(frame.directory);
    if (!ok) (void)RemoveTree(destination);
    return ok;
}

struct FileSizeFrame {
    DIR* directory;
    std::string path;
};

struct FileSizeScan {
    std::vector<FileSizeFrame> stack;
    uint64_t bytes = 0;
};

FileSizeScan g_file_size_scan;

void CancelFileSizeScan() {
    while (!g_file_size_scan.stack.empty()) {
        closedir(g_file_size_scan.stack.back().directory);
        g_file_size_scan.stack.pop_back();
    }
    g_file_size_scan.bytes = 0;
}

static bool ScanSize(const char* absolute, uint64_t* size, bool* done, bool missing_is_empty) {
    if (absolute == nullptr && size == nullptr && done == nullptr) {
        CancelFileSizeScan();
        return true;
    }
    if (absolute != nullptr) {
        struct stat info = {};
        CancelFileSizeScan();
        if (stat(absolute, &info) != 0) {
            if (!missing_is_empty || errno != ENOENT) return false;
            *size = 0;
            *done = true;
            return true;
        }
        if (!S_ISDIR(info.st_mode)) {
            g_file_size_scan.bytes = static_cast<uint64_t>(info.st_size);
        } else {
            DIR* directory = opendir(absolute);
            if (directory == nullptr) return false;
            g_file_size_scan.stack.push_back({directory, absolute});
        }
    }
    for (int budget = 0; budget < 12 && !g_file_size_scan.stack.empty(); ++budget) {
        FileSizeFrame& frame = g_file_size_scan.stack.back();
        errno = 0;
        struct dirent* item = readdir(frame.directory);
        if (item == nullptr) {
            if (errno != 0) {
                CancelFileSizeScan();
                return false;
            }
            closedir(frame.directory);
            g_file_size_scan.stack.pop_back();
            continue;
        }
        if (std::strcmp(item->d_name, ".") == 0 ||
            std::strcmp(item->d_name, "..") == 0) continue;
        const std::string child = frame.path + "/" + item->d_name;
        struct stat info = {};
        if (stat(child.c_str(), &info) != 0) {
            CancelFileSizeScan();
            return false;
        }
        if (S_ISDIR(info.st_mode)) {
            DIR* nested = opendir(child.c_str());
            if (nested == nullptr) {
                CancelFileSizeScan();
                return false;
            }
            g_file_size_scan.stack.push_back({nested, child});
        } else {
            g_file_size_scan.bytes += static_cast<uint64_t>(info.st_size);
        }
    }
    if (size != nullptr) *size = g_file_size_scan.bytes;
    if (done != nullptr) *done = g_file_size_scan.stack.empty();
    return true;
}

bool FileSize(void*, const char* path, uint64_t* size, bool* done) {
    char absolute[PXSYS_REFERENCE_FILE_PATH_MAX + 64];
    if (path && !BuildAbsolutePath(path, absolute, sizeof(absolute))) return false;
    return ScanSize(path ? absolute : nullptr, size, done, false);
}

bool AppDataSize(void*, const char* identity, uint64_t* size, bool* done) {
    char absolute[PXSYS_REFERENCE_FILE_PATH_MAX + 64];
    if (identity && pxa_host_private_usage_path(identity, absolute, sizeof(absolute)) != PXA_STATUS_OK)
        return false;
    return ScanSize(identity ? absolute : nullptr, size, done, true);
}

bool LoadFileDefault(void*, uint32_t type, pxsys_reference_file_handler_key_t* choice) {
    nvs_handle_t handle;
    if (nvs_open(kPreferencesNamespace, NVS_READONLY, &handle) != ESP_OK) return false;
    char key[13];
    std::snprintf(key, sizeof(key), "view%08lx", static_cast<unsigned long>(type));
    size_t size = sizeof(*choice);
    const esp_err_t status = nvs_get_blob(handle, key, choice, &size);
    nvs_close(handle);
    return status == ESP_OK && size == sizeof(*choice);
}

bool SaveFileDefault(void*, uint32_t type, const pxsys_reference_file_handler_key_t* choice) {
    nvs_handle_t handle;
    if (nvs_open(kPreferencesNamespace, NVS_READWRITE, &handle) != ESP_OK) return false;
    char key[13];
    std::snprintf(key, sizeof(key), "view%08lx", static_cast<unsigned long>(type));
    esp_err_t status = choice ? nvs_set_blob(handle, key, choice, sizeof(*choice))
                              : nvs_erase_key(handle, key);
    if (status == ESP_OK) status = nvs_commit(handle);
    nvs_close(handle);
    return status == ESP_OK || (!choice && status == ESP_ERR_NVS_NOT_FOUND);
}

bool RequestFileInstall(void*, const char* path) {
    char absolute[PXSYS_REFERENCE_FILE_PATH_MAX + 64];
    return path != nullptr && BuildAbsolutePath(path, absolute, sizeof(absolute)) &&
           pxa_host_request_install_package_file(absolute);
}

bool ManageFile(void*, const char* path, const char* destination,
                pxsys_reference_file_action_t action) {
    char absolute[PXSYS_REFERENCE_FILE_PATH_MAX + 64];
    char target[PXSYS_REFERENCE_FILE_PATH_MAX + 64];
    FileManagerVolume mounts[PXA_ESP_STORAGE_MAX_VOLUMES];
    const size_t mount_count = FileManagerVolumes(mounts);
    if (action == PXSYS_REFERENCE_FILE_ACTION_MKDIR) {
        return destination != nullptr && destination[0] != '\0' &&
               BuildAbsolutePath(destination, target, sizeof(target)) &&
               !IsFileManagerMountOrAncestor(target, mounts, mount_count) &&
               mkdir(target, 0775) == 0;
    }
    if (!BuildAbsolutePath(path, absolute, sizeof(absolute)) ||
        IsFileManagerMountOrAncestor(absolute, mounts, mount_count)) return false;
    if (action == PXSYS_REFERENCE_FILE_ACTION_DELETE)
        return RemoveTree(absolute);
    if (action == PXSYS_REFERENCE_FILE_ACTION_INSTALL) {
        const char* extension = std::strrchr(path, '.');
        return extension != nullptr && std::strcmp(extension, ".pxa") == 0 &&
               pxa_host_request_install_package_file(absolute);
    }
    if (destination == nullptr || destination[0] == '\0' ||
        !BuildAbsolutePath(destination, target, sizeof(target)) ||
        IsFileManagerMountOrAncestor(target, mounts, mount_count)) return false;
    struct stat info = {};
    if (stat(absolute, &info) != 0 || stat(target, &info) == 0) return false;
    const size_t source_length = std::strlen(absolute);
    pxa_volume_info_t source_volume;
    const bool case_insensitive =
        pxa_esp_storage_resolve_volume(absolute, &source_volume) == PXA_STATUS_OK &&
        (source_volume.capabilities & PXA_VOLUME_CASE_INSENSITIVE);
    const int comparison = case_insensitive
        ? strncasecmp(absolute, target, source_length)
        : std::strncmp(absolute, target, source_length);
    if (comparison == 0 &&
        target[source_length] == '/') return false;
    if (action == PXSYS_REFERENCE_FILE_ACTION_RENAME ||
        action == PXSYS_REFERENCE_FILE_ACTION_MOVE) {
        if (rename(absolute, target) == 0) return true;
        if (action == PXSYS_REFERENCE_FILE_ACTION_RENAME) return false;
    }
    if (action != PXSYS_REFERENCE_FILE_ACTION_COPY &&
        action != PXSYS_REFERENCE_FILE_ACTION_MOVE) return false;
    if (!CopyTree(absolute, target)) return false;
    if (action == PXSYS_REFERENCE_FILE_ACTION_MOVE &&
        !RemoveTree(absolute)) return false;
    return true;
}
#endif  // CONFIG_PXSYS_REFERENCE_UI_BUILTIN_SETTINGS

void PublishDisplayProfile(void*, const pxsys_display_profile_t* display) {
    if (display == nullptr) return;
    // Keep the density source read by the Guest Host in step with live profile
    // changes as well as the initial board profile.
    lv_lock();
    if (auto* panel = lv_display_get_default(); panel != nullptr)
        lv_display_set_dpi(panel, display->density_dpi);
    lv_unlock();
    pxsys_reference_layout_t layout;
    pxa_window_insets_t safe = {};
    pxa_window_insets_t bars = {};
    safe.top = display->safe_insets.top;
    safe.right = display->safe_insets.right;
    safe.bottom = display->safe_insets.bottom;
    safe.left = display->safe_insets.left;
    if (kUseReferenceUi &&
        pxsys_reference_layout_compute(display, &layout) == PXSYS_STATUS_OK) {
#if CONFIG_PXSYS_REFERENCE_UI_STATUS_BAR
        bars.top = layout.status_bar.y + layout.status_bar.height;
#endif
#if CONFIG_PXSYS_REFERENCE_UI_NAVIGATION_BAR
#if CONFIG_PXSYS_REFERENCE_UI_NAVIGATION_GESTURES
        // The input strip remains present when its visual handle is hidden.
        // Fullscreen apps need this exclusion to keep bottom controls usable.
        bars.bottom =
            pxsys_reference_layout_gesture_strip_height(layout.size_class);
#else
        bars.bottom = display->height - layout.navigation_bar.y;
#endif
#endif
#if CONFIG_PXSYS_REFERENCE_UI_BACK_GESTURE && CONFIG_PXSYS_REFERENCE_UI_NAVIGATION_GESTURES
        bars.left = pxsys_reference_layout_back_gesture_inset(
            &layout, pxsys_reference_layout_back_gesture_width());
#endif
    }
    (void)pxa_host_set_window_insets(&safe, &bars);
    const uint16_t radii[4] = {
        display->corner_radii.top_left,
        display->corner_radii.top_right,
        display->corner_radii.bottom_right,
        display->corner_radii.bottom_left,
    };
    (void)pxa_host_set_display_geometry(static_cast<uint32_t>(display->shape),
                                         radii);
}

bool CreateSystem(const pxa_board_port_t* board,
                  const pxa_product_profile_t* profile,
                  const pxsys_display_profile_t& initial_display) {
    pxsys_allocator_t allocator = {};
    allocator.struct_size = sizeof(allocator);
    allocator.allocate = Allocate;
    allocator.release = Release;

    lv_display_t* display = board->display(board->context);
    if (display == nullptr) {
        ESP_LOGE(kTag, "Board did not provide an LVGL display");
        return false;
    }

    pxsys_lvgl_renderer_config_t renderer_config;
    pxsys_lvgl_renderer_config_init(&renderer_config);
    renderer_config.max_surfaces = 24;
    renderer_config.parent = lv_screen_active();
    renderer_config.allocator = allocator;
    pxsys_status_t status = pxsys_lvgl_renderer_create(&renderer_config, &g_renderer);
    if (status != PXSYS_STATUS_OK) {
        ESP_LOGE(kTag, "LVGL renderer failed: %s", pxsys_status_name(status));
        return false;
    }

    pxsys_renderer_provider_t renderer_provider;
    status = pxsys_lvgl_renderer_provider(g_renderer, &renderer_provider);
    if (status != PXSYS_STATUS_OK)
        return false;

    pxsys_standard_system_config_t system_config;
    pxsys_standard_system_config_init(&system_config);
    if (!pxa_board_update_status(&system_config.initial_system_status))
        return false;
    system_config.max_apps = profile->max_apps;
    system_config.max_instances = profile->max_instances;
    system_config.max_tasks = profile->max_tasks;
    system_config.allocator = allocator;
    system_config.initial_renderer = &renderer_provider;
    const auto initial_scheme = g_preferences.has_scheme
        ? static_cast<pxsys_color_scheme_t>(g_preferences.scheme)
        : profile->display_scheme;
    pxsys_theme_snapshot_init(&system_config.initial_theme, initial_scheme);
    system_config.initial_theme.configured_mode =
        initial_scheme == PXSYS_COLOR_SCHEME_DARK
            ? PXSYS_THEME_MODE_DARK : PXSYS_THEME_MODE_LIGHT;
    system_config.initial_theme.contrast =
        static_cast<pxsys_contrast_t>(g_preferences.contrast);
    if (g_preferences.has_palette || system_config.initial_theme.contrast == PXSYS_CONTRAST_HIGH)
        (void)pxsys_theme_snapshot_apply_palette(
            &system_config.initial_theme,
            g_preferences.has_palette
                ? static_cast<pxsys_theme_palette_t>(g_preferences.palette)
                : PXSYS_THEME_PALETTE_BLUE);
    if (pxsys_locale_snapshot_init(&system_config.initial_locale,
            pxsys_string_from_cstr(InitialLocale(profile->locale))) != PXSYS_STATUS_OK) {
        return false;
    }
    system_config.initial_display = initial_display;
    pxsys_reference_theme_adapt_display(&system_config.initial_display,
                                        &system_config.initial_theme);
    system_config.network_control_context = board->context;
    system_config.set_network_enabled = board->set_network_enabled;
    system_config.control_context = board->context;
    system_config.set_level = board->set_level;
#if PXA_BLUETOOTH_AVAILABLE
    system_config.set_toggle = pxa_bluetooth_set_toggle;
#endif
#if PXA_GUEST_BLUETOOTH
    static pxa_bluetooth_backend_t guest_bluetooth;
    if (pxsys_bt_guest_backend_init(pxa_bluetooth_provider(), &guest_bluetooth) == PXSYS_STATUS_OK)
        pxa_esp_bluetooth_set_backend(&guest_bluetooth);
#endif
    status = pxsys_standard_system_create(&system_config, &g_system);
    if (status != PXSYS_STATUS_OK) {
        ESP_LOGE(kTag, "Standard system failed: %s", pxsys_status_name(status));
        return false;
    }

    pxsys_esp_pxa_bridge_config_t bridge_config;
    pxsys_esp_pxa_bridge_config_init(&bridge_config);
    bridge_config.system = g_system;
    bridge_config.allocator = allocator;
    bridge_config.catalog_synced = RefreshLauncherApps;
    bridge_config.task_foregrounded = [](const pxsys_app_identity_t* app, pxsys_instance_ref_t instance) {
        pxsys_reference_lvgl_task_foregrounded(g_reference_ui, app, instance);
    };
    bridge_config.task_destroyed = [](pxsys_instance_ref_t instance) {
        pxsys_reference_lvgl_task_destroyed(g_reference_ui, instance);
    };
    status = pxsys_esp_pxa_bridge_create(&bridge_config, &g_bridge);
    if (status != PXSYS_STATUS_OK) {
        ESP_LOGE(kTag, "PXA bridge failed: %s", pxsys_status_name(status));
        return false;
    }

    ESP_LOGI(kTag, "Startup bridge ready at %lu ms", static_cast<unsigned long>(esp_log_timestamp()));
    if constexpr (kUseReferenceUi) {
        pxsys_reference_lvgl_config_t ui_config;
        pxsys_reference_lvgl_config_init(&ui_config);
        ui_config.max_launcher_apps = profile->max_apps;
        ui_config.system = g_system;
        if (board->capture_displayed_rgb565 != nullptr) {
            ui_config.screenshot_context = const_cast<pxa_board_port_t*>(board);
            ui_config.screenshot_start = pxa_screenshot_start;
            ui_config.screenshot_result = pxa_screenshot_result;
        }
        ui_config.parent = CreateReferenceUiViewport(
            display, system_config.initial_display.width,
            system_config.initial_display.height);
        if (ui_config.parent == nullptr) return false;
        if (ui_config.parent != lv_display_get_layer_top(display))
            g_reference_ui_viewport = ui_config.parent;
        if (profile->font_path != nullptr && *profile->font_path)
            (void)pxa_esp_font_source_acquire(profile->font_path,&g_typography_source);
        const char* font_path=pxa_esp_font_source_path(g_typography_source);
#if PXA_EMBED_SYSTEM_UI_BITMAP
        static lv_font_t system_ui_bitmaps[PXSYS_TYPOGRAPHY_ROLE_COUNT];
#if PXA_SYSTEM_UI_BITMAP_P4 || PXA_SYSTEM_UI_BITMAP_GAMEKIT2
        static lv_font_t system_ui_symbols[PXSYS_TYPOGRAPHY_ROLE_COUNT];
#else
        const bool use_ui_bitmaps = IsFactorySystemUiFont(profile->font_path);
#endif
#endif
        for (size_t i = 0; i < PXSYS_TYPOGRAPHY_ROLE_COUNT; ++i) {
            const uint16_t size = system_config.initial_theme.typography_px[i];
            const lv_font_t* fallback = kTypographySymbolFallbacks[i];
#if CONFIG_LV_FONT_MONTSERRAT_18
            if (size >= 18) fallback = &lv_font_montserrat_18;
#endif
            if (size >= 20) fallback = &lv_font_montserrat_20;
#if CONFIG_LV_FONT_MONTSERRAT_24
            if (size >= 24) fallback = &lv_font_montserrat_24;
#endif
            // Embedded system text and icons work before a font volume is available.
#if PXA_SYSTEM_UI_BITMAP_P4 || PXA_SYSTEM_UI_BITMAP_GAMEKIT2
            system_ui_symbols[i] = *fallback;
            system_ui_symbols[i].fallback = LoadFont(font_path, size, &g_typography_fonts[i], nullptr);
            ui_config.fonts[i] = SystemUiBitmapFont(size, &system_ui_symbols[i], system_ui_bitmaps[i]);
#else
            ui_config.fonts[i] = LoadFont(font_path, size, &g_typography_fonts[i], fallback);
#if PXA_EMBED_SYSTEM_UI_BITMAP
            if (use_ui_bitmaps && g_typography_fonts[i] != nullptr)
                ui_config.fonts[i] = SystemUiBitmapFont(
                    size, ui_config.fonts[i], system_ui_bitmaps[i]);
#endif
#endif
        }
        ui_config.text_font = ui_config.fonts[PXSYS_TYPOGRAPHY_BODY];
        ui_config.title_font = ui_config.fonts[PXSYS_TYPOGRAPHY_HEADLINE];
        pxa_host_set_dialog_fonts(ui_config.text_font, ui_config.fonts[PXSYS_TYPOGRAPHY_LABEL],
                                  ui_config.fonts[PXSYS_TYPOGRAPHY_CAPTION], ui_config.fonts[PXSYS_TYPOGRAPHY_TITLE]);
        ui_config.features = PXSYS_REFERENCE_UI_HOME | PXSYS_REFERENCE_UI_SETTINGS;
#if CONFIG_PXSYS_REFERENCE_UI_STATUS_BAR
        ui_config.features |= PXSYS_REFERENCE_UI_STATUS_BAR;
#endif
#if CONFIG_PXSYS_REFERENCE_UI_NAVIGATION_BAR
        ui_config.features |= PXSYS_REFERENCE_UI_NAVIGATION_BAR;
#endif
#if CONFIG_PXSYS_REFERENCE_UI_NOTIFICATION_SHADE
        ui_config.features |= PXSYS_REFERENCE_UI_NOTIFICATION_SHADE;
#endif
#if CONFIG_PXSYS_REFERENCE_UI_WALLPAPER
        ui_config.features |= PXSYS_REFERENCE_UI_WALLPAPER;
#endif
#if CONFIG_PXSYS_REFERENCE_UI_BUILTIN_SETTINGS
        ui_config.features |= PXSYS_REFERENCE_UI_SOUND_SETTINGS |
                              PXSYS_REFERENCE_UI_DEVICE_INFO |
                              PXSYS_REFERENCE_UI_APP_MANAGER |
                              PXSYS_REFERENCE_UI_FILE_MANAGER;
        ui_config.device_info = FillDeviceInfo;
        ui_config.app_manager_context = g_bridge;
        ui_config.app_list = ListManagedApps;
        ui_config.app_data_size = AppDataSize;
        ui_config.input_method_list = ListInputMethods;
        ui_config.input_method_preferences = [](void*,pxsys_reference_input_method_preferences_t* value,bool save) {
            pxa_ime_preferences_t preferences{value->layout,value->language};
            const bool success=pxa_host_input_method_preferences(&preferences,save);
            if (success) *value={preferences.layout,preferences.language};
            return success;
        };
        ui_config.input_method_select = [](void*,const char* identity) { return pxa_host_select_input_method(identity); };
        ui_config.input_method_focus = [](void*,void* textarea) {
            return pxa_host_focus_input_method(textarea);
        };
        ui_config.input_method_managed = [](void*,void* textarea) { return pxa_host_input_method_managed(textarea); };
        ui_config.app_action = ManageApp;
        ui_config.launcher_order_load = LoadLauncherOrder;
        ui_config.launcher_order_save = SaveLauncherOrder;
        ui_config.app_permission_context = nullptr;
        ui_config.app_permission_list = ListAppPermissions;
        ui_config.app_permission_set = SetAppPermission;
        ui_config.file_list = ListFiles;
        ui_config.file_modified = FileModified;
        ui_config.file_default_load = LoadFileDefault;
        ui_config.file_default_save = SaveFileDefault;
        ui_config.file_action = ManageFile;
        ui_config.file_install = RequestFileInstall;
        ui_config.file_size = FileSize;
#endif
#if CONFIG_PXSYS_REFERENCE_UI_NAVIGATION_GESTURES
        ui_config.navigation_mode = PXSYS_NAVIGATION_GESTURES;
#else
        ui_config.navigation_mode = PXSYS_NAVIGATION_BUTTONS;
#endif
        ui_config.allocator = allocator;
        std::memset(ui_config.publisher_root, 0x52, sizeof(ui_config.publisher_root));
        ui_config.app_metadata_context = g_bridge;
        ui_config.resolve_app_metadata = ResolveAppMetadata;
        ui_config.app_icon_context = g_bridge;
        ui_config.resolve_app_icon = ResolveAppIcon;
#if defined(CONFIG_PXA_DOIT2_LCD_CLOCK_HZ)
        ui_config.launcher_thumbnail_bytes = 64 * 1024;
        ui_config.launcher_page_ready = pxa_gamekit_launcher_ready;
        ui_config.launcher_poll = pxsys_esp_pxa_bridge_launcher_poll;
        ui_config.launcher_pool_bytes = 384 * 1024;
        ui_config.launcher_preview = [](void*, size_t index, pxsys_app_identity_t* id,
                                        const char** name, lv_draw_buf_t* buf) -> size_t {
            if (!id && !name && !buf) return pxa_host_launcher_preview_count();
            const auto* row = pxa_host_launcher_preview(index);
            if (!row) return 0;
            if (id) {
                std::memcpy(id->publisher_root, row->publisher_root, sizeof(id->publisher_root));
                id->app_id = pxsys_string_from_cstr(row->app_id);
            }
            if (name) *name = row->name;
            return !buf || (buf->header.cf == LV_COLOR_FORMAT_ARGB8888 && buf->header.w == buf->header.h &&
                pxa_host_launcher_preview_icon(index, buf->data, buf->header.w, buf->header.stride));
        };
        ui_config.launcher_raster = [](void* context, const pxsys_app_descriptor_t* app,
                                       lv_draw_buf_t* raster, bool save) {
            return raster->header.w == raster->header.h &&
                raster->header.cf == LV_COLOR_FORMAT_ARGB8888 &&
                pxsys_esp_pxa_bridge_launcher_thumbnail(context, app, raster->data, raster->header.w,
                                                        raster->header.stride, save);
        };
#elif defined(PXA_LAUNCHER_THUMBNAIL_BYTES)
        ui_config.launcher_thumbnail_bytes = PXA_LAUNCHER_THUMBNAIL_BYTES;
#elif CONFIG_IDF_TARGET_ESP32P4
        ui_config.launcher_thumbnail_bytes = 288 * 1024;
#endif
        ui_config.memory_info = ReadMemoryInfo;
        ui_config.preview_overlay = OverlaySurfacePreview;
        ui_config.capture_application = CaptureApplicationSurface;
        ui_config.capture_task_preview = CaptureTaskSurface;
        ui_config.interrupt_launch_animation = pxa_host_interrupt_launch_animation;
        ui_config.application_presentation_changed = [](void*, bool visible) {
            pxa_esp_surface_set_presentation_visible(visible);
        };
        ui_config.system_overlay_changed = [](void*, bool visible) {
            if (visible)
                pxa_esp_surface_runtime_modal_enter();
            else
                pxa_esp_surface_runtime_modal_leave();
        };
        ui_config.system_overlay_objects_changed =
            [](void*, lv_obj_t* const* objects, size_t count) {
                pxa_esp_ui_set_canvas_covered_top(
                    count ? pxsys_reference_lvgl_covered_top(g_reference_ui) : 0);
                pxa_esp_system_overlay_set_reference_objects(objects, count);
            };
        ui_config.performance_context = const_cast<pxa_board_port_t*>(board);
        ui_config.performance_get = DeveloperGet;
        ui_config.performance_set = DeveloperSet;
#if CONFIG_PXADB_LAN
        ui_config.pxadb_lan_endpoint = pxadb::ReadLanEndpoint;
#endif
#if PXA_BLUETOOTH_AVAILABLE
        ui_config.bluetooth = pxa_bluetooth_provider();
#endif
        ui_config.wifi_scan = ScanWifi;
        ui_config.wifi_scan_start = StartWifiScan;
        ui_config.wifi_scan_on_open = OpenWifiScan;
        ui_config.wifi_details = WifiDetails;
        ui_config.wifi_join_status = WifiJoinStatus;
        ui_config.wifi_connect = ConnectWifi;
        ui_config.wifi_connect_saved = ConnectSavedWifi;
        ui_config.wifi_current = CurrentWifi;
        ui_config.wifi_saved_list = ListSavedWifi;
        ui_config.wifi_forget = ForgetSavedWifi;
        ui_config.idle_policy = g_preferences.idle_policy;
        ui_config.idle_context = const_cast<pxa_board_port_t*>(board);
        ui_config.idle_save = SaveIdlePolicy;
        ui_config.idle_dim = board->set_idle_dim != nullptr ? ApplyIdleDim : nullptr;
        ui_config.idle_lock = board->idle_screen_off != nullptr
                                  ? IdleScreenOff : nullptr;
        ESP_LOGI(kTag, "Startup desktop config ready at %lu ms", static_cast<unsigned long>(esp_log_timestamp()));
        status = pxsys_reference_lvgl_create(&ui_config, &g_reference_ui);
        ESP_LOGI(kTag, "Startup desktop created at %lu ms", static_cast<unsigned long>(esp_log_timestamp()));
        if (status == PXSYS_STATUS_OK)
            status = pxsys_reference_lvgl_start(g_reference_ui);
        if (status != PXSYS_STATUS_OK) {
            ESP_LOGE(kTag, "Reference UI failed: %s", pxsys_status_name(status));
            return false;
        }
#if CONFIG_LV_USE_FREETYPE && !PXA_SYSTEM_UI_BITMAP_P4 && !PXA_SYSTEM_UI_BITMAP_GAMEKIT2
        if (g_typography_fonts[PXSYS_TYPOGRAPHY_BODY] && g_settings_font_timer == nullptr) {
            g_settings_font_warmup = {};
            g_settings_font_timer = lv_timer_create(WarmSettingsFont, 32, nullptr);
        }
#endif
    }

    status = pxsys_display_service_subscribe(
        pxsys_standard_system_display(g_system), nullptr,
        PublishDisplayProfile);
    if (status != PXSYS_STATUS_OK) return false;
    g_display_observer_registered = true;
    PublishDisplayProfile(nullptr, &system_config.initial_display);
    pxa_board_display_attach_system(g_system);
    if (board->system_ready != nullptr)
        board->system_ready(board->context, g_system, g_reference_ui);
    status = pxsys_theme_service_subscribe(
        pxsys_standard_system_theme(g_system), nullptr, SaveTheme);
    if (status != PXSYS_STATUS_OK) return false;
    g_theme_observer_registered = true;
    status = pxsys_locale_service_subscribe(
        pxsys_standard_system_locale(g_system), nullptr, SaveLocale);
    if (status != PXSYS_STATUS_OK) return false;
    g_locale_observer_registered = true;
    status = pxsys_system_status_service_subscribe(
        pxsys_standard_system_status(g_system), nullptr, SaveLevels);
    if (status != PXSYS_STATUS_OK) return false;
    g_status_observer_registered = true;
    return true;
}
}  // namespace

#if CONFIG_PXSYS_REFERENCE_UI && CONFIG_PXSYS_REFERENCE_UI_BUILTIN_SETTINGS
extern "C" pxa_status_t pxa_product_open_with(const char* identity,const char* path,uint64_t epoch,bool choose) {
    lv_lock();
    pxsys_instance_ref_t current{};
    pxsys_instance_snapshot_t snapshot{};
    snapshot.struct_size=sizeof(snapshot);
    pxa_status_t status=PXA_STATUS_DENIED;
    if (g_reference_ui && g_system && identity && std::strlen(identity)>65 && identity[64]==':' &&
        pxsys_task_manager_task(pxsys_standard_system_tasks(g_system),0,&current,&snapshot)==PXSYS_STATUS_OK &&
        snapshot.app) {
        const auto& caller=snapshot.app->identity;
        static constexpr char hex[]="0123456789abcdef";
        bool match=caller.app_id.size==std::strlen(identity+65) &&
            !std::memcmp(caller.app_id.data,identity+65,caller.app_id.size);
        for (size_t i=0;match && i<sizeof(caller.publisher_root);++i)
            match=identity[2*i]==hex[caller.publisher_root[i]>>4] &&
                identity[2*i+1]==hex[caller.publisher_root[i]&15];
        if (match) {
            switch (pxsys_reference_lvgl_view_file(g_reference_ui,current,path,epoch,choose)) {
                case PXSYS_STATUS_OK: status=PXA_STATUS_OK; break;
                case PXSYS_STATUS_NOT_FOUND: status=PXA_STATUS_NOT_FOUND; break;
                case PXSYS_STATUS_BUSY: status=PXA_STATUS_BUSY; break;
                case PXSYS_STATUS_UNSUPPORTED: status=PXA_STATUS_UNSUPPORTED; break;
                case PXSYS_STATUS_INVALID_ARGUMENT: status=PXA_STATUS_INVALID_ARGUMENT; break;
                case PXSYS_STATUS_NO_MEMORY:
                case PXSYS_STATUS_RESOURCE_LIMIT: status=PXA_STATUS_RESOURCE_LIMIT; break;
                case PXSYS_STATUS_DENIED: break;
                default: status=PXA_STATUS_UNAVAILABLE; break;
            }
        }
    }
    lv_unlock();
    return status;
}
#endif

extern "C" void pxa_product_profile_init(pxa_product_profile_t* profile) {
    if (profile == nullptr) return;
    std::memset(profile, 0, sizeof(*profile));
    profile->struct_size = sizeof(*profile);
    profile->locale = "en-US";
    profile->display_scheme = PXSYS_COLOR_SCHEME_DARK;
    profile->max_apps = 80;
    profile->max_instances = 24;
    profile->max_tasks = 24;
    profile->mount_storage = true;
}

extern "C" bool pxa_integration_start(const pxa_product_profile_t* profile) {
    const pxa_board_port_t* board = pxa_board_current();
    if (profile == nullptr || profile->struct_size != sizeof(*profile) ||
        board == nullptr || g_system != nullptr)
        return false;
    if (board->initialize_before_storage && !board->initialize(board->context)) return false;
    if (profile->mount_storage && !MountPxaStorage()) return false;
    ESP_LOGI(kTag, "Startup storage ready at %lu ms", static_cast<unsigned long>(esp_log_timestamp()));
    if (!board->initialize_before_storage && !board->initialize(board->context)) return false;
    /* Boards may explicitly select SD during initialization. Without such a
     * selection, the primary registered volume is also a usable media source. */
    char media_mount[128];
    if (pxa_esp_storage_media_mount(media_mount, sizeof(media_mount)) != PXA_STATUS_OK) {
        const auto media_status = pxa_esp_storage_select_app_media(CONFIG_PXA_MOUNT_POINT);
        if (media_status != PXA_STATUS_OK)
            ESP_LOGI(kTag, "No default app media volume: %ld", long(media_status));
    }
    if (!pxa_system_clock_initialize()) return false;
    ESP_LOGI(kTag, "Startup board ready at %lu ms", static_cast<unsigned long>(esp_log_timestamp()));
    // Host semantic fonts are created during initialization, before CreateSystem.
    // Publish density now and pass the same profile to the shell; a later DPI
    // update changes dp layout but cannot resize already-created font objects.
    auto* display = board->display(board->context);
    if (display == nullptr) {
        ESP_LOGE(kTag, "Board did not provide an LVGL display");
        return false;
    }
    pxsys_display_profile_t initial_display = {};
    board->display_profile(board->context, &initial_display);
    if (initial_display.density_dpi == 0) initial_display.density_dpi = 160;
    lv_lock();
    lv_display_set_dpi(display, initial_display.density_dpi);
#if PXA_SYSTEM_UI_BITMAP_P4 || PXA_SYSTEM_UI_BITMAP_GAMEKIT2
    // Host dialogs and the app keyboard can run before the reference UI exists.
    static lv_font_t builtin_body, builtin_title;
#if PXA_SYSTEM_UI_BITMAP_GAMEKIT2
    const unsigned body_px = pxsys_reference_display_scale_px(&initial_display, 16);
    const unsigned title_px = pxsys_reference_display_scale_px(&initial_display, 24);
#else
    constexpr unsigned body_px = 19, title_px = 24;
#endif
    pxa_host_set_ui_fallback_fonts(
        SystemUiBitmapFont(body_px, &lv_font_montserrat_20, builtin_body),
        SystemUiBitmapFont(title_px, &lv_font_montserrat_20, builtin_title));
#endif
    lv_unlock();
    ESP_LOGI(kTag, "Display prepared for Host: %ux%u dpi=%u",
             static_cast<unsigned>(initial_display.width),
             static_cast<unsigned>(initial_display.height),
             static_cast<unsigned>(initial_display.density_dpi));
    if (!pxa_host_initialize()) {
        ShowStartupRecovery(board);
        return false;
    }
    ESP_LOGI(kTag, "Startup Host ready at %lu ms", static_cast<unsigned long>(esp_log_timestamp()));
    LoadUserPreferences();
    if (board->set_level != nullptr) {
        if (g_preferences.has_volume)
            (void)board->set_level(board->context, PXSYS_LEVEL_CONTROL_VOLUME,
                                   g_preferences.volume);
        if (g_preferences.has_brightness)
            (void)board->set_level(board->context, PXSYS_LEVEL_CONTROL_BRIGHTNESS,
                                   g_preferences.brightness);
    }
    const bool locked = board->lock_display != nullptr
        ? board->lock_display(board->context, 2000) : lvgl_port_lock(2000);
    if (!locked) return false;
    lv_lock();
    bool started = CreateSystem(board, profile, initial_display);
#if PXA_BLUETOOTH_AVAILABLE
    if (started) {
        g_bluetooth_gamepad_timer = lv_timer_create(PollBluetoothGamepad, 100, nullptr);
        started = g_bluetooth_gamepad_timer != nullptr;
        if (started) WatchBluetoothPointers(display, true);
    }
#endif
    lv_unlock();
    if (board->unlock_display != nullptr)
        board->unlock_display(board->context);
    else
        lvgl_port_unlock();
    if (!started) {
        pxa_integration_stop();
        return false;
    }
    if (board->show_initial_frame != nullptr)
        board->show_initial_frame(board->context);
    const uint32_t ui_ready_ms = esp_log_timestamp();
    if (board->configure_diagnostics != nullptr &&
        !board->configure_diagnostics(board->context))
        ESP_LOGW(kTag, "Board diagnostics are unavailable");
#if PXA_START_RUNTIME_BEFORE_PXADB
    // These boards need the larger contiguous runtime stack before allocating
    // the debugger's internal stack. Both stacks must remain flash-safe.
    const bool runtime_started = pxa_host_start_runtime();
#endif
#if CONFIG_PXADB_ENABLED
    // PXADB task stacks need contiguous internal RAM; reserve them before
    // the Guest runtime starts allocating its own tasks.
    if (pxa_board_performance_get(PXSYS_REFERENCE_PXADB)
#if PXA_START_RUNTIME_BEFORE_PXADB
        && runtime_started
#endif
    ) {
        const esp_err_t result = pxadb::Start();
        if (result != ESP_OK)
            ESP_LOGW(kTag, "PXADB startup failed: %s; free_sram=%u largest_sram=%u",
                     esp_err_to_name(result),
                     static_cast<unsigned>(heap_caps_get_free_size(
                         MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
                     static_cast<unsigned>(heap_caps_get_largest_free_block(
                         MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)));
    }
#endif
#if !PXA_START_RUNTIME_BEFORE_PXADB
    const bool runtime_started = pxa_host_start_runtime();
#endif
    // Report the saved first-frame timestamp after diagnostics changes UART speed.
    ESP_LOGI(kTag, "Startup UI ready at %lu ms", static_cast<unsigned long>(ui_ready_ms));
    if (!runtime_started) {
        pxadb::Stop();
        return false;
    }
#if PXA_BLUETOOTH_AVAILABLE
    pxa_bluetooth_restore();
#endif
    ESP_LOGI(kTag, "PXA System started through board port");
    return true;
}

extern "C" void pxa_integration_stop(void) {
#if PXA_BLUETOOTH_AVAILABLE
    if (g_bluetooth_gamepad_timer) {
        const auto* board = pxa_board_current();
        WatchBluetoothPointers(board->display(board->context), false);
        lv_timer_delete(g_bluetooth_gamepad_timer);
        g_bluetooth_gamepad_timer = nullptr;
        g_bluetooth_navigation.Deinitialize();
        g_bluetooth_gamepad = {};
        (void)pxa_host_post_external_controller_state(false, 0);
    }
    pxa_bluetooth_suspend();
#endif
    if (g_status_observer_registered && g_system != nullptr) {
        (void)pxsys_system_status_service_unsubscribe(
            pxsys_standard_system_status(g_system), nullptr, SaveLevels);
        g_status_observer_registered = false;
    }
    if (g_theme_observer_registered && g_system != nullptr) {
        (void)pxsys_theme_service_unsubscribe(
            pxsys_standard_system_theme(g_system), nullptr, SaveTheme);
        g_theme_observer_registered = false;
    }
    if (g_locale_observer_registered && g_system != nullptr) {
        (void)pxsys_locale_service_unsubscribe(
            pxsys_standard_system_locale(g_system), nullptr, SaveLocale);
        g_locale_observer_registered = false;
    }
    g_theme_observer_seen = false;
    g_status_observer_seen = false;
    g_locale_observer_seen = false;
    if (g_display_observer_registered && g_system != nullptr) {
        (void)pxsys_display_service_unsubscribe(
            pxsys_standard_system_display(g_system), nullptr,
            PublishDisplayProfile);
        g_display_observer_registered = false;
    }
#if CONFIG_LV_USE_FREETYPE && !PXA_SYSTEM_UI_BITMAP_P4 && !PXA_SYSTEM_UI_BITMAP_GAMEKIT2
    if (g_settings_font_timer) {
        lv_timer_delete(g_settings_font_timer);
        g_settings_font_timer = nullptr;
    }
#endif
    if (g_reference_ui != nullptr) {
        (void)pxsys_reference_lvgl_destroy(g_reference_ui);
        g_reference_ui = nullptr;
    }
    if (g_reference_ui_viewport != nullptr) {
        lv_obj_delete(g_reference_ui_viewport);
        g_reference_ui_viewport = nullptr;
    }
    if (g_bridge != nullptr) {
        (void)pxsys_esp_pxa_bridge_destroy(g_bridge);
        g_bridge = nullptr;
    }
    if (g_system != nullptr) {
        pxa_board_display_attach_system(nullptr);
        (void)pxsys_standard_system_destroy(g_system);
        g_system = nullptr;
    }
    pxa_host_set_dialog_fonts(nullptr, nullptr, nullptr, nullptr);
    if (g_renderer != nullptr) {
        (void)pxsys_lvgl_renderer_destroy(g_renderer);
        g_renderer = nullptr;
    }
#if CONFIG_LV_USE_FREETYPE
    for (size_t i = 0; i < PXSYS_TYPOGRAPHY_ROLE_COUNT; ++i) {
        if (g_typography_fonts[i] != nullptr)
            lv_freetype_font_delete(g_typography_fonts[i]);
    }
#endif
    std::memset(g_typography_fonts, 0, sizeof(g_typography_fonts));
    (void)pxa_esp_font_source_release(&g_typography_source);
}

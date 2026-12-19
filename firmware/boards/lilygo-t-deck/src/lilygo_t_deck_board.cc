// SPDX-License-Identifier: MIT
// LilyGo T-Deck / T-Deck Plus. Written from the vendor's published pin map
// and the component datasheets; not yet verified on hardware.
#include "t_deck.h"

namespace {
using namespace lilygo_t_deck;
TDeck g_board;
const pxa_board_port_t kPort = {
    .struct_size = sizeof(pxa_board_port_t),
    .initialize = [](void*) { return g_board.Initialize(); },
    .display = [](void*) { return g_board.display(); },
    .display_profile = [](void*, pxsys_display_profile_t* output) {
        if (!output) return;
        pxsys_display_profile_init(output, kWidth, kHeight);
        output->density_dpi = CONFIG_PXA_TDECK_DENSITY_DPI;
        output->shape = PXSYS_DISPLAY_SHAPE_RECTANGLE;
        output->safe_insets = {0, 0, 0, 0};
    },
    .set_network_enabled = [](void*, pxsys_network_type_t type, uint8_t enabled) {
        return type == PXSYS_NETWORK_WIFI && g_board.SetWifi(enabled)
            ? PXSYS_STATUS_OK : PXSYS_STATUS_UNSUPPORTED;
    },
    .set_level = [](void*, pxsys_level_control_t control, uint8_t percent) {
        if (control == PXSYS_LEVEL_CONTROL_VOLUME) g_board.SetVolume(percent);
        else if (control == PXSYS_LEVEL_CONTROL_BRIGHTNESS) g_board.SetBrightness(percent);
        else return PXSYS_STATUS_UNSUPPORTED;
        return PXSYS_STATUS_OK;
    },
    .performance_get = [](void*, pxsys_reference_performance_option_t option) {
        return pxa_board_performance_get(option);
    },
    .performance_set = [](void*, pxsys_reference_performance_option_t option, bool enabled) {
        return pxa_board_performance_set(option, enabled);
    },
    .system_ready = [](void*, pxsys_standard_system_t* system, pxsys_reference_lvgl_t* ui) {
        g_board.AttachSystem(system, ui);
    },
    .show_initial_frame = [](void*) { g_board.ShowInitialFrame(); },
    .configure_diagnostics = [](void*) { return g_board.ConfigureDiagnostics(); },
    .capture_displayed_rgb565 = [](void*, uint16_t* pixels, size_t count) { return g_board.Capture(pixels, count); },
    .set_idle_dim = [](void*, bool enabled, uint8_t percent) { g_board.SetIdleDim(enabled, percent); },
    .idle_screen_off = [](void*) { g_board.ScreenOff(); },
    .lock_display = [](void*, uint32_t timeout_ms) { return g_board.LockDisplay(timeout_ms); },
    .unlock_display = [](void*) { g_board.UnlockDisplay(); },
    .wake_for_gamepad = [](void*) { return g_board.WakeForGamepad(); },
};
}

extern "C" const pxa_board_port_t* pxa_board_selected(void) { return &kPort; }

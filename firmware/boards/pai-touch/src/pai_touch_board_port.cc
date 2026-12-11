#include "board_pai_touch.h"
#include "pxa_board.h"

#include <pxa_board_common/display_profile.h>
#include <pxa_board_common/register.h>

#include "pai_touch_hardware.h"
#include "parallel_sw_rotation_flush.h"
#include "pxa_board_api.h"
#include <esp_lvgl_port.h>

namespace {
PaiTouchHardware g_hardware;

bool Initialize(void*) {
    return g_hardware.Initialize();
}

lv_display_t* Display(void*) {
    return g_hardware.display();
}

void DisplayProfile(void*, pxsys_display_profile_t* output) {
    static constexpr pxa_board_common::DisplayProfile kProfile = {
        .width = 296,
        .height = 240,
        .shape = PXSYS_DISPLAY_SHAPE_ROUNDED_RECTANGLE,
        .corner_radii = {58, 58, 58, 58},
        .safe_insets = {8, 10, 8, 10},
    };
    pxa_board_common::ApplyDisplayProfile(kProfile, output);
}

pxsys_status_t SetNetworkEnabled(void*, pxsys_network_type_t network,
                                 uint8_t enabled) {
    if (network != PXSYS_NETWORK_WIFI) return PXSYS_STATUS_UNSUPPORTED;
    g_hardware.SetWifiEnabled(enabled != 0);
    return PXSYS_STATUS_OK;
}

pxsys_status_t SetLevel(void*, pxsys_level_control_t control, uint8_t percent) {
    if (control == PXSYS_LEVEL_CONTROL_VOLUME) {
        g_hardware.SetVolume(percent);
        return PXSYS_STATUS_OK;
    }
    if (control == PXSYS_LEVEL_CONTROL_BRIGHTNESS) {
        g_hardware.SetBrightness(percent);
        return PXSYS_STATUS_OK;
    }
    return PXSYS_STATUS_UNSUPPORTED;
}

bool PerformanceGet(void*, pxsys_reference_performance_option_t option) {
    return g_hardware.PerformanceGet(option);
}

bool PerformanceSet(void*, pxsys_reference_performance_option_t option,
                    bool enabled) {
    return g_hardware.PerformanceSet(option, enabled);
}

void SystemReady(void*, pxsys_standard_system_t* system,
                 pxsys_reference_lvgl_t* reference_ui) {
    g_hardware.AttachSystem(system, reference_ui);
}

void ShowInitialFrame(void*) {
    g_hardware.ShowInitialFrame();
}

void SetIdleDim(void*, bool enabled, uint8_t percent) {
    g_hardware.SetIdleDim(enabled, percent);
}

void IdleScreenOff(void*) {
    g_hardware.AutoScreenOff();
}

bool ConfigureDiagnostics(void*) {
    return g_hardware.ConfigurePxadbControls();
}

bool CaptureDisplayedRgb565(void*, uint16_t* pixels, size_t pixel_count) {
    zuowei_pai_touch::ParallelSoftwareRotationFlush::CompletedFrameInfo info;
    return zuowei_pai_touch::ParallelSoftwareRotationFlush::SnapshotCompletedFrame(
        pixels, pixel_count, false, pdMS_TO_TICKS(30), &info);
}

const pxa_board_port_t kPort = {
    .struct_size = sizeof(pxa_board_port_t),
    .context = nullptr,
    .initialize = Initialize,
    .display = Display,
    .display_profile = DisplayProfile,
    .set_network_enabled = SetNetworkEnabled,
    .set_level = SetLevel,
    .performance_get = PerformanceGet,
    .performance_set = PerformanceSet,
    .system_ready = SystemReady,
    .show_initial_frame = ShowInitialFrame,
    .configure_diagnostics = ConfigureDiagnostics,
    .capture_displayed_rgb565 = CaptureDisplayedRgb565,
    .set_idle_dim = SetIdleDim,
    .idle_screen_off = IdleScreenOff,
    .lock_display = [](void*, uint32_t timeout) { return lvgl_port_lock(timeout); },
    .unlock_display = [](void*) { lvgl_port_unlock(); },
    .supported_rotations = 15,
    .set_display_rotation = [](void*, uint8_t rotation) {
        return g_hardware.SetDisplayRotation(rotation);
    },
    .wake_for_gamepad = [](void*) { return g_hardware.WakeScreenOnKeyPress(); },
};
}  // namespace

extern "C" bool board_pai_touch_register(void) {
    return pxa_board_register(&kPort);
}

PXA_BOARD_REGISTER_SELECTED(board_pai_touch_register)

#include <pxa_board_common/selected.h>
#include <pxa_board_common/display_profile.h>
#include <pxa_board_common/lvgl_surface.h>
#include "pxa_board_config.h"
#include "hardware.h"

namespace {
lv_display_t* screen;
pxa_board_common::LvglSurface presenter;

bool Initialize(void*) {
    if (screen) return true;
    auto* display = StartHardware();
    if (!display || !LockDisplay(nullptr, 2000)) return false;
    lv_lock();
    const bool ready = lv_display_get_horizontal_resolution(display) == board_config::width &&
                       lv_display_get_vertical_resolution(display) == board_config::height &&
                       presenter.Attach(display);
    lv_unlock();
    UnlockDisplay(nullptr);
    if (ready) screen = display;
    return ready;
}

void Profile(void*, pxsys_display_profile_t* output) {
    pxa_board_common::ApplyDisplayProfile(
        {board_config::width, board_config::height, board_config::dpi}, output);
}
}  // namespace

extern "C" const pxa_board_port_t* pxa_board_selected(void) {
    static const pxa_board_port_t port = {
        .struct_size = sizeof(pxa_board_port_t),
        .initialize = Initialize,
        .display = [](void*) { return screen; },
        .display_profile = Profile,
        .lock_display = LockDisplay,
        .unlock_display = UnlockDisplay,
    };
    return &port;
}

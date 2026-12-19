#include "hardware.h"
#include "pxa_board_config.h"
#include <esp_lvgl_port.h>

#error PXA_BOARD_BRINGUP_REQUIRED: call the BSP once and return its display

lv_display_t* StartHardware() {
    // The BSP owns the panel, LVGL, input, task and tick. Return its real display.
    // Replace StartBspDisplay with the function provided by your BSP.
    return StartBspDisplay();
}

// For a custom BSP task, replace BOTH functions with its recursive lock pair.
bool LockDisplay(void*, uint32_t timeout_ms) { return lvgl_port_lock(timeout_ms); }
void UnlockDisplay(void*) { lvgl_port_unlock(); }

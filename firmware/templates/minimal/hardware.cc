#include "hardware.h"
#include "pxa_board_config.h"
#include <esp_lvgl_port.h>

#error PXA_BOARD_BRINGUP_REQUIRED: initialize your board and return its LVGL display

lv_display_t* StartHardware() {
    return InitializeBoard();
}

bool LockDisplay(void*, uint32_t timeout_ms) { return lvgl_port_lock(timeout_ms); }
void UnlockDisplay(void*) { lvgl_port_unlock(); }

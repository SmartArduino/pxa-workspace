#include "hardware.h"
#include "pxa_board_config.h"

#error PXA_BOARD_BRINGUP_REQUIRED: implement the display, input and matching lock pair

lv_display_t* StartHardware() {
    // Own LVGL tick and task, display flush completion, and input here.
    return StartBoardDisplay();
}

bool LockDisplay(void*, uint32_t ms) { return BoardLock(ms); }
void UnlockDisplay(void*) { BoardUnlock(); }

#pragma once
#include <lvgl.h>

lv_display_t* StartHardware();
bool LockDisplay(void*, uint32_t timeout_ms);
void UnlockDisplay(void*);

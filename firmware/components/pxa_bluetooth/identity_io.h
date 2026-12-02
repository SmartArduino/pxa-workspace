#pragma once

#include "pxsys/bluetooth.h"
#include "esp_err.h"

/* The buffer initially contains the product default. A missing key preserves it. */
esp_err_t pxa_bt_load_name(char name[PXSYS_BT_NAME_MAX]);
esp_err_t pxa_bt_save_name(const char *name);

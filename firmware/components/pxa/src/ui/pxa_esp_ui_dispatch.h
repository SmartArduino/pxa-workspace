#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "lvgl.h"

/* Optional board hooks. Calls and completion run under the LVGL lock. A
 * board only queues work here, never invokes the callback on the producer.
 * Boards without a dedicated owner queue keep their existing LVGL dispatch. */
extern bool pxa_board_post_ui(void (*)(void *), void *) __attribute__((weak));
extern bool pxa_board_set_ui_alarm(void (*)(void), uint32_t) __attribute__((weak));
static inline lv_result_t pxa_esp_ui_post(lv_async_cb_t callback, void *context) {
    if (pxa_board_post_ui && pxa_board_post_ui(callback, context)) return LV_RESULT_OK;
    return lv_async_call(callback, context);
}

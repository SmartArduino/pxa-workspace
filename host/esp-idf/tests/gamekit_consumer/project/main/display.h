// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { GAMEKIT_WIDTH = 320, GAMEKIT_HEIGHT = 240 };
bool gamekit_display_start(void);
void gamekit_display_status(void);

#ifdef __cplusplus
}
#endif

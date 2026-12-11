// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <pxsys/status.h>

pxsys_status_t pxa_screenshot_start(void* board, uint16_t width, uint16_t height);
pxsys_status_t pxa_screenshot_result(void*);

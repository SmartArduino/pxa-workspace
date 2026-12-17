// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "pxa/pxa_esp_surface.h"
/* Up to 80 Hz for 300 seconds. PERF START allocates both arrays in PSRAM.
 * PERF CLEAR releases them. Production and ordinary short probes are unchanged. */
#undef PXA_ESP_SURFACE_PERF_CAPACITY
#define PXA_ESP_SURFACE_PERF_CAPACITY 24576u

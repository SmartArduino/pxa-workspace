// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "pxa/runtime.h"

pxa_status_t pxa_esp_native_emulator_open(
    pxa_runtime_t *runtime, pxa_component_t component,
    const pxa_message_view_t *message, const char *identity, const char *root);

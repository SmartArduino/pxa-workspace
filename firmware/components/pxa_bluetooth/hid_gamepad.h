// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "pxa_bluetooth.h"

enum { PXA_HID_MAP_MAX = 512, PXA_HID_REPORT_MAX = 64, PXA_HID_FIELDS_MAX = 48 };

typedef struct {
    uint16_t offset, usage;
    uint8_t size, id;
    int32_t min, max;
} pxa_hid_field_t;

typedef struct {
    uint16_t bits[256];
    pxa_hid_field_t fields[PXA_HID_FIELDS_MAX];
    uint8_t count;
} pxa_hid_gamepad_t;

bool pxa_hid_gamepad_parse(pxa_hid_gamepad_t *pad, const uint8_t *map, size_t length);
bool pxa_hid_gamepad_has_report(const pxa_hid_gamepad_t *pad, uint8_t id);
bool pxa_hid_gamepad_decode(const pxa_hid_gamepad_t *pad, uint8_t id,
                            const uint8_t *data, size_t length, pxa_bt_gamepad_input_t *input);

// SPDX-License-Identifier: Apache-2.0
#pragma once

#include "hid_gamepad.h"

enum {
    HOGP_SERVICE = 0x1812, HOGP_MAP = 0x2a4b, HOGP_REPORT = 0x2a4d,
    HOGP_CCCD = 0x2902, HOGP_REFERENCE = 0x2908
};

/* One outgoing BLE connection. All calls run on the Bluetooth host task.
 * An operation returns false if it could not start. A started operation
 * completes through the corresponding callback below. */
typedef struct {
    bool (*secure)(void);
    bool (*read)(uint16_t handle, bool report_map);
    bool (*descriptors)(uint16_t value, uint16_t end);
    bool (*subscribe)(uint16_t value, uint16_t cccd);
    void (*ready)(void);
} pxa_hogp_ops_t;

bool pxa_hogp_begin(const pxa_hogp_ops_t *ops, uint16_t service_end);
void pxa_hogp_characteristic(uint16_t uuid, uint16_t definition, uint16_t value, bool notify);
void pxa_hogp_characteristics_done(bool ok);
void pxa_hogp_secured(bool ok);
void pxa_hogp_read(uint16_t handle, const uint8_t *data, size_t length, bool complete);
void pxa_hogp_descriptor(uint16_t uuid, uint16_t handle);
void pxa_hogp_descriptors_done(bool ok);
void pxa_hogp_subscribed(bool ok);
void pxa_hogp_input(uint16_t handle, const uint8_t *data, size_t length);
void pxa_hogp_reset(void);

// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdint.h>

typedef enum {
    ESPP4_ST7102,
    ESPP4_JD9165T,
    ESPP4_JD9365DA,
    ESPP4_RX050T,
    ESPP4_RX101Q,
} espp4_a_panel_id_t;

typedef uint16_t (*espp4_a_touch_id_fn)(void *context);

// RX050T reports 93 65 24, overlapping the JD9365DA family. Resolve RX
// by the TDDI silicon ID before accepting a generic 93 65 match.
static inline espp4_a_panel_id_t espp4_a_match_panel(const uint8_t *dcs,
                                                     espp4_a_touch_id_fn read_id, void *context)
{
    if (dcs) {
        const uint16_t family = (dcs[0] << 8) | dcs[1];
        if (family == 0x9165 && dcs[2] == 0) return ESPP4_JD9165T;
        if (family == 0x9084) return ESPP4_RX050T;
        if (family == 0x9386) return ESPP4_RX101Q;
    }
    const uint16_t chip = read_id ? read_id(context) : 0;
    if (chip == 0x9084) return ESPP4_RX050T;
    if (chip == 0x9386) return ESPP4_RX101Q;
    if (dcs && dcs[0] == 0x93 && dcs[1] == 0x65) return ESPP4_JD9365DA;
    return ESPP4_ST7102;
}

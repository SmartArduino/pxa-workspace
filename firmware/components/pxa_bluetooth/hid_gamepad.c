// SPDX-License-Identifier: Apache-2.0
#include "hid_gamepad.h"

#include <string.h>
#include "pxa/ui.h"

enum { DESKTOP = 1, SIMULATION = 2, BUTTON = 9, X = 0x30, Y = 0x31, HAT = 0x39,
       Z = 0x32, RX = 0x33, RY = 0x34, RZ = 0x35,
       D_PAD_UP = 0x90, D_PAD_DOWN, D_PAD_RIGHT, D_PAD_LEFT };

typedef struct {
    uint32_t page, size, count, id;
    int32_t min, max;
} globals_t;

typedef struct {
    uint32_t usages[32], first, last;
    unsigned count;
} locals_t;

static int32_t signed_value(uint32_t value, unsigned bits)
{
    if (bits && bits < 32 && (value & (UINT32_C(1) << (bits - 1))))
        value |= UINT32_MAX << bits;
    return (int32_t)value;
}

static uint32_t usage_at(const locals_t *local, unsigned index)
{
    if (index < local->count) return local->usages[index];
    if (local->first && local->last >= local->first) {
        index -= local->count;
        return index <= local->last - local->first ? local->first + index : local->last;
    }
    return local->count ? local->usages[local->count - 1] : 0;
}

static bool gamepad_usage(uint32_t usage)
{
    unsigned page = usage >> 16;
    unsigned code = usage & 0xffff;
    return (page == BUTTON && code >= 1 && code <= 8) ||
           (page == DESKTOP && ((code >= X && code <= RZ) || code == HAT ||
                               code == 0x3d || code == 0x3e ||
                               (code >= D_PAD_UP && code <= D_PAD_LEFT))) ||
           (page == SIMULATION && (code == 0xc4 || code == 0xc5));
}

static bool add_input(pxa_hid_gamepad_t *pad, const globals_t *g, const locals_t *local,
                      bool gamepad, uint32_t flags)
{
    if (!g->size || !g->count || g->size > 32 || g->count > PXA_HID_REPORT_MAX * 8)
        return false;
    unsigned offset = pad->bits[g->id];
    unsigned end = offset + g->size * g->count;
    if (end > PXA_HID_REPORT_MAX * 8) return false;
    pad->bits[g->id] = end;
    if (!gamepad || (flags & 7) != 2) return true; /* Data, Variable, Absolute. */
    for (unsigned i = 0; i < g->count; ++i) {
        uint32_t usage = usage_at(local, i);
        if (!gamepad_usage(usage)) continue;
        if (pad->count == PXA_HID_FIELDS_MAX) return false;
        pad->fields[pad->count++] = (pxa_hid_field_t){
            .offset = offset + i * g->size, .usage = (usage >> 8 & 0xff00) | (usage & 0xff),
            .size = g->size, .id = g->id, .min = g->min, .max = g->max,
        };
    }
    return true;
}

bool pxa_hid_gamepad_parse(pxa_hid_gamepad_t *pad, const uint8_t *map, size_t length)
{
    memset(pad, 0, sizeof(*pad));
    if (!map || length > PXA_HID_MAP_MAX) return false;
    globals_t global = {0}, saved[4];
    unsigned saved_count = 0, depth = 0, gamepad_depth = 0;
    locals_t local = {0};
    for (size_t i = 0; i < length;) {
        uint8_t item = map[i++];
        if (item == 0xfe) {
            if (length - i < 2 || map[i] > length - i - 2) return false;
            i += 2 + map[i];
            continue;
        }
        unsigned size = item & 3;
        if (size == 3) size = 4;
        if (size > length - i) return false;
        uint32_t value = 0;
        for (unsigned n = 0; n < size; ++n) value |= (uint32_t)map[i++] << (8 * n);
        switch (item & 0xfc) {
        case 0x04: global.page = value & 0xffff; break;
        case 0x14: global.min = signed_value(value, 8 * size); break;
        case 0x24:
            global.max = global.min < 0 ? signed_value(value, 8 * size) :
                         (value <= INT32_MAX ? (int32_t)value : INT32_MAX);
            break;
        case 0x74: global.size = value; break;
        case 0x84:
            if (!value || value > UINT8_MAX) return false;
            global.id = value;
            break;
        case 0x94: global.count = value; break;
        case 0xa4:
            if (saved_count == sizeof(saved) / sizeof(saved[0])) return false;
            saved[saved_count++] = global;
            break;
        case 0xb4:
            if (!saved_count) return false;
            global = saved[--saved_count];
            break;
        case 0x08:
        case 0x18:
        case 0x28:
            if (size < 4) value |= global.page << 16;
            if ((item & 0xfc) == 0x18) local.first = value;
            else if ((item & 0xfc) == 0x28) local.last = value;
            else if (local.count < sizeof(local.usages) / sizeof(local.usages[0]))
                local.usages[local.count++] = value;
            break;
        case 0xa0:
            ++depth;
            if (value == 1 && !gamepad_depth &&
                (usage_at(&local, 0) == 0x10004 || usage_at(&local, 0) == 0x10005))
                gamepad_depth = depth;
            break;
        case 0xc0:
            if (!depth) return false;
            if (depth == gamepad_depth) gamepad_depth = 0;
            --depth;
            break;
        case 0x80:
            if (!add_input(pad, &global, &local, gamepad_depth != 0, value)) return false;
            break;
        default: break;
        }
        if ((item & 0x0c) == 0) memset(&local, 0, sizeof(local));
    }
    return depth == 0 && saved_count == 0 && pad->count != 0;
}

bool pxa_hid_gamepad_has_report(const pxa_hid_gamepad_t *pad, uint8_t id)
{
    for (unsigned i = 0; i < pad->count; ++i)
        if (pad->fields[i].id == id) return true;
    return false;
}

static uint32_t button_usage(unsigned usage)
{
    static const uint32_t buttons[] = {
        PXA_UI_CONTROLLER_A, PXA_UI_CONTROLLER_B,
        PXA_UI_CONTROLLER_X, PXA_UI_CONTROLLER_Y,
        PXA_UI_CONTROLLER_L, PXA_UI_CONTROLLER_R,
        PXA_UI_CONTROLLER_SELECT, PXA_UI_CONTROLLER_START,
    };
    return usage <= sizeof(buttons) / sizeof(buttons[0]) ? buttons[usage - 1] : 0;
}

static uint32_t field_buttons(const pxa_hid_field_t *field, int64_t value)
{
    if ((field->usage >> 8) == BUTTON) return value ? button_usage(field->usage & 0xff) : 0;
    switch (field->usage) {
    case 0x13d: return value ? PXA_UI_CONTROLLER_START : 0;
    case 0x13e: return value ? PXA_UI_CONTROLLER_SELECT : 0;
    case 0x190: return value ? PXA_UI_CONTROLLER_UP : 0;
    case 0x191: return value ? PXA_UI_CONTROLLER_DOWN : 0;
    case 0x192: return value ? PXA_UI_CONTROLLER_RIGHT : 0;
    case 0x193: return value ? PXA_UI_CONTROLLER_LEFT : 0;
    default: break;
    }
    if (value < field->min || value > field->max || field->max <= field->min) return 0;
    const int64_t position = value - field->min;
    const int64_t range = (int64_t)field->max - field->min;
    if (field->usage == 0x139) {
        static const uint32_t directions[] = {
            PXA_UI_CONTROLLER_UP, PXA_UI_CONTROLLER_UP | PXA_UI_CONTROLLER_RIGHT,
            PXA_UI_CONTROLLER_RIGHT, PXA_UI_CONTROLLER_RIGHT | PXA_UI_CONTROLLER_DOWN,
            PXA_UI_CONTROLLER_DOWN, PXA_UI_CONTROLLER_DOWN | PXA_UI_CONTROLLER_LEFT,
            PXA_UI_CONTROLLER_LEFT, PXA_UI_CONTROLLER_LEFT | PXA_UI_CONTROLLER_UP,
        };
        if (range != 3 && range != 7) return 0;
        return directions[position * (range == 3 ? 2 : 1)];
    }
    if (field->usage == 0x2c4 || field->usage == 0x2c5)
        return position * 2 > range ? (field->usage == 0x2c4 ? PXA_UI_CONTROLLER_R : PXA_UI_CONTROLLER_L) : 0;
    if (position * 3 < range)
        return field->usage == 0x130 ? PXA_UI_CONTROLLER_LEFT : PXA_UI_CONTROLLER_UP;
    if (position * 3 > range * 2)
        return field->usage == 0x130 ? PXA_UI_CONTROLLER_RIGHT : PXA_UI_CONTROLLER_DOWN;
    return 0;
}

static int16_t axis_position(const pxa_hid_field_t *field, int64_t value)
{
    const int64_t range = (int64_t)field->max - field->min;
    if (range <= 0 || value < field->min || value > field->max) return 0;
    return (int16_t)(((value - field->min) * UINT16_MAX + range / 2) / range + INT16_MIN);
}

bool pxa_hid_gamepad_decode(const pxa_hid_gamepad_t *pad, uint8_t id,
                            const uint8_t *data, size_t length, pxa_bt_gamepad_input_t *input)
{
    if (!data || !input || length != (pad->bits[id] + 7u) / 8u) return false;
    pxa_bt_gamepad_input_t result = {0};
    uint8_t present = 0;
    int16_t alternative[2] = {0};
    bool found = false;
    for (unsigned i = 0; i < pad->count; ++i) {
        const pxa_hid_field_t *field = &pad->fields[i];
        if (field->id != id) continue;
        uint32_t raw = 0;
        for (unsigned n = 0; n < field->size; ++n) {
            unsigned bit = field->offset + n;
            raw |= (uint32_t)((data[bit / 8] >> (bit % 8)) & 1u) << n;
        }
        int64_t value = field->min < 0 ? (int64_t)signed_value(raw, field->size) : (int64_t)raw;
        if (field->usage >= 0x130 && field->usage <= 0x135) {
            unsigned axis = (field->usage & 0xff) - X;
            if (field->max > field->min) {
                present |= 1u << axis;
                const int16_t position = axis_position(field, value);
                if (axis < 2) {
                    result.axes[axis] = position;
                    result.stick_buttons |= field_buttons(field, value);
                } else if (axis == Z - X || axis == RZ - X) {
                    alternative[axis == RZ - X] = position;
                } else {
                    result.axes[axis - 1] = position;
                }
            }
        } else {
            result.buttons |= field_buttons(field, value);
        }
        found = true;
    }
    if ((present & 3) == 3) result.sticks |= 1;
    else {
        result.axes[0] = result.axes[1] = 0;
        result.buttons |= result.stick_buttons;
        result.stick_buttons = 0;
    }
    if ((present & 0x18) == 0x18) result.sticks |= 2;
    else if ((present & 0x24) == 0x24) {
        result.axes[2] = alternative[0];
        result.axes[3] = alternative[1];
        result.sticks |= 2;
    } else result.axes[2] = result.axes[3] = 0;
    *input = result;
    return found;
}

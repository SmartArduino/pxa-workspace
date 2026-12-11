// SPDX-License-Identifier: Apache-2.0
#include <assert.h>

#include "hogp.h"
#include "pxa/ui.h"
#include "pxa_bluetooth.h"

static bool locked;
void test_enter(void) { assert(!locked); locked = true; }
void test_leave(void) { assert(locked); locked = false; }
void test_log(const char *tag, const char *format, ...) { (void)tag; (void)format; }

void pxa_bt_radio_input_changed(pxsys_bt_input_state_t state) { (void)state; }

static const uint8_t descriptor[] = {
    0x05, 0x01, 0x09, 0x05, 0xa1, 0x01, 0x85, 0x02, // Game Pad, report 2
    0x09, 0x30, 0x09, 0x31, 0x15, 0x81, 0x25, 0x7f, // Signed X/Y
    0x75, 0x08, 0x95, 0x02, 0x81, 0x02,
    0x09, 0x39, 0x15, 0x01, 0x25, 0x08, 0x75, 0x04, // Hat + padding
    0x95, 0x01, 0x81, 0x42, 0x81, 0x03,
    0x85, 0x03, 0x05, 0x09, 0x19, 0x01, 0x29, 0x08, // Buttons in report 3
    0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x08, 0x81, 0x02, 0xc0,
    0x05, 0x01, 0x09, 0x06, 0xa1, 0x01, 0x85, 0x04, // Unrelated keyboard
    0x05, 0x07, 0x09, 0x04, 0x81, 0x02, 0xc0,
};

static bool secure(void) { return true; }

static bool read_attribute(uint16_t handle, bool map)
{
    assert(map ? handle == 3 : handle == 7 || handle == 11 || handle == 15);
    return true;
}

static bool descriptors(uint16_t value, uint16_t end)
{
    assert((value == 5 || value == 9 || value == 13) && end == value + 2);
    return true;
}

static bool subscribe(uint16_t value, uint16_t cccd)
{
    assert((value == 5 || value == 13) && cccd == value + 1);
    return true;
}

static void check_state(uint32_t expected, bool expected_connected)
{
    pxa_bt_gamepad_input_t input;
    bool connected;
    assert(pxa_bluetooth_gamepad_state(&input, &connected));
    assert((input.buttons | input.stick_buttons) == expected && connected == expected_connected);
}

int main(void)
{
    pxa_hid_gamepad_t gamepad;
    pxa_bt_gamepad_input_t input;
    const uint8_t center[] = {0, 0, 0};
    const uint8_t diagonal[] = {0, 0, 2};
    const uint8_t left[] = {0x81, 0, 0};
    const uint8_t actions[] = {0x91};
    assert(!pxa_hid_gamepad_parse(&gamepad, descriptor, sizeof(descriptor) - 1));
    assert(pxa_hid_gamepad_parse(&gamepad, descriptor, sizeof(descriptor)));
    assert(pxa_hid_gamepad_decode(&gamepad, 2, left, sizeof(left), &input));
    assert(!input.buttons && input.stick_buttons == PXA_UI_CONTROLLER_LEFT);
    assert(input.sticks == 1 && input.axes[0] == INT16_MIN && input.axes[1] >= 0 && input.axes[1] < 256);
    const uint8_t partial_left[] = {0xc0, 0, 0};
    assert(pxa_hid_gamepad_decode(&gamepad, 2, partial_left, sizeof(partial_left), &input));
    assert(input.sticks == 1 && input.axes[0] < -15000 && input.axes[0] > -18000);
    assert(!pxa_hid_gamepad_decode(&gamepad, 2, left, 2, &input));
    assert(!pxa_hid_gamepad_has_report(&gamepad, 4));

    static const pxa_hogp_ops_t ops = { secure, read_attribute, descriptors, subscribe, NULL };
    assert(pxa_hogp_begin(&ops, 15));
    pxa_hogp_characteristic(HOGP_MAP, 2, 3, false);
    pxa_hogp_characteristic(HOGP_REPORT, 4, 5, true);
    pxa_hogp_characteristic(HOGP_REPORT, 8, 9, true);
    pxa_hogp_characteristic(HOGP_REPORT, 12, 13, true);
    pxa_hogp_characteristics_done(true);
    pxa_hogp_secured(true);
    pxa_hogp_read(3, descriptor, 18, false);
    pxa_hogp_read(3, descriptor + 18, sizeof(descriptor) - 18, true);
    pxa_hogp_descriptor(HOGP_CCCD, 6);
    pxa_hogp_descriptor(HOGP_REFERENCE, 7);
    pxa_hogp_descriptors_done(true);
    const uint8_t ref1[] = {2, 1}, output[] = {3, 2}, ref2[] = {3, 1};
    pxa_hogp_read(7, ref1, sizeof(ref1), true);
    pxa_hogp_subscribed(true);
    pxa_hogp_descriptor(HOGP_CCCD, 10);
    pxa_hogp_descriptor(HOGP_REFERENCE, 11);
    pxa_hogp_descriptors_done(true);
    pxa_hogp_read(11, output, sizeof(output), true);
    pxa_hogp_descriptor(HOGP_CCCD, 14);
    pxa_hogp_descriptor(HOGP_REFERENCE, 15);
    pxa_hogp_descriptors_done(true);
    pxa_hogp_read(15, ref2, sizeof(ref2), true);
    pxa_hogp_subscribed(true);
    check_state(0, true);
    pxa_hogp_input(5, diagonal, sizeof(diagonal));
    pxa_hogp_input(13, actions, sizeof(actions));
    pxa_hogp_input(5, center, sizeof(center));
    uint32_t directions = PXA_UI_CONTROLLER_UP | PXA_UI_CONTROLLER_RIGHT;
    uint32_t pressed = PXA_UI_CONTROLLER_A | PXA_UI_CONTROLLER_L | PXA_UI_CONTROLLER_START;
    check_state(directions, true);
    check_state(directions | pressed, true);
    check_state(pressed, true);
    pxa_hogp_input(5, left, sizeof(left));
    pxa_hogp_input(5, center, sizeof(center));
    bool connected;
    assert(pxa_bluetooth_gamepad_state(&input, &connected));
    assert(connected && input.stick_buttons == PXA_UI_CONTROLLER_LEFT &&
           input.axes[0] == INT16_MIN);
    assert(pxa_bluetooth_gamepad_state(&input, &connected));
    assert(connected && !input.stick_buttons && input.axes[0] >= 0 && input.axes[0] < 256);
    const uint8_t hat_right[] = {0, 0, 3}, hat_left[] = {0, 0, 7};
    pxa_hogp_input(5, hat_right, sizeof(hat_right));
    pxa_hogp_input(5, hat_left, sizeof(hat_left));
    check_state(pressed | PXA_UI_CONTROLLER_RIGHT, true);
    check_state(pressed | PXA_UI_CONTROLLER_LEFT, true);
    pxa_hogp_reset();
    check_state(0, false);
}

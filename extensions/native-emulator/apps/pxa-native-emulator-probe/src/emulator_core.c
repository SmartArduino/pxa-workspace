// SPDX-License-Identifier: Apache-2.0
#include "pxa_native_emulator.h"

#define PEANUT_GB_12_COLOUR 0
#include "peanut_gb.h"

typedef struct {
    struct gb_s gb;
    pxa_emulator_frame_t *frame;
    uint32_t number;
} emulator_state_t;

/* Original ROM-only test cartridge. It fills tile zero and scrolls the LCD
 * in VBlank. Pressing Right advances the scroll by two pixels per frame. */
static const uint8_t cartridge[] = {
    [0x100] = 0xc3, 0x50, 0x01,               /* JP $0150 */
    [0x134] = 'P', 'X', 'A', 'N', 'A', 'T', 'I', 'V', 'E',
    [0x14d] = 0x37,                            /* header checksum */
    [0x150] = 0xf3, 0xaf, 0xe0, 0x40,         /* DI; XOR A; LCD off */
    0x3e, 0xe4, 0xe0, 0x47,                   /* DMG palette */
    0x21, 0x00, 0x80, 0x06, 0x10, 0x3e, 0x96, /* HL=VRAM; B=16; A=pattern */
    0x22, 0x2f, 0x05, 0x20, 0xfb,             /* store inverted alternate bytes */
    0x3e, 0x91, 0xe0, 0x40,                   /* LCD on */
    0x3e, 0x20, 0xe0, 0x00, 0x0e, 0x00,       /* select direction; C=scroll */
    0xf0, 0x44, 0xfe, 0x90, 0x30, 0xfa,       /* wait for active scan */
    0xf0, 0x44, 0xfe, 0x90, 0x38, 0xfa,       /* wait for VBlank */
    0x3e, 0x20, 0xe0, 0x00,                   /* latch current direction keys */
    0xf0, 0x00, 0xcb, 0x47, 0x20, 0x01, 0x0c, /* Right adds one extra pixel */
    0x0c, 0x79, 0xe0, 0x43, 0x18, 0xe3,        /* apply SCX; repeat */
};

static uint8_t read_cartridge(struct gb_s *gb, uint_fast32_t address) {
    (void)gb;
    return address < sizeof(cartridge) ? cartridge[address] : 0;
}

static void draw_line(struct gb_s *gb, const uint8_t *pixels, uint_fast8_t line) {
    static const uint16_t palette[] = {0xef9f, 0xa714, 0x44b1, 0x1128};
    emulator_state_t *state = gb->direct.priv;
    uint16_t *row = state->frame->pixels + line * PXA_NATIVE_EMULATOR_WIDTH;
    for (unsigned x = 0; x < PXA_NATIVE_EMULATOR_WIDTH; ++x)
        row[x] = palette[pixels[x] & 3u];
}

#ifdef PXA_EMULATOR_PIC
__attribute__((section(".text.pxa_entry"), used))
#endif
int32_t pxa_emulator_entry(uint32_t operation, void *memory,
                          pxa_emulator_frame_t *frame) {
    emulator_state_t *state = memory;
    switch (operation) {
    case PXA_EMULATOR_STATE_BYTES:
        return sizeof(*state);
    case PXA_EMULATOR_RESET:
        if (gb_init(&state->gb, read_cartridge, NULL, NULL, NULL, state)
            != GB_INIT_NO_ERROR)
            return -1;
        gb_init_lcd(&state->gb, draw_line);
        return 0;
    case PXA_EMULATOR_STEP:
        state->frame = frame;
        state->gb.direct.joypad = (uint8_t)~frame->buttons;
        gb_run_frame(&state->gb);
        frame->number = ++state->number;
        state->frame = NULL;
        return 0;
    default:
        return -1;
    }
}

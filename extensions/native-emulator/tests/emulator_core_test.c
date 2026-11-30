// SPDX-License-Identifier: Apache-2.0
#include "pxa_native_emulator.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

static uint32_t run(unsigned alternate_input, unsigned *colors) {
    const int32_t size = pxa_emulator_entry(PXA_EMULATOR_STATE_BYTES, NULL, NULL);
    assert(size > 0 && size < 64 * 1024);
    void *state = calloc(1, (size_t)size);
    pxa_emulator_frame_t *frame = calloc(1, sizeof(*frame));
    assert(state && frame);
    assert(pxa_emulator_entry(PXA_EMULATOR_RESET, state, NULL) == 0);
    uint32_t hash = UINT32_C(2166136261);
    *colors = 0;
    for (unsigned i = 0; i < 120; ++i) {
        frame->buttons = alternate_input && (i / 30u) % 2u ? 0x10u : 0u;
        assert(pxa_emulator_entry(PXA_EMULATOR_STEP, state, frame) == 0);
        assert(frame->number == i + 1);
        for (unsigned n = 0; n < sizeof(frame->pixels) / sizeof(frame->pixels[0]); ++n) {
            const uint16_t color = frame->pixels[n];
            if (color == 0xa714) *colors |= 1u;
            if (color == 0x44b1) *colors |= 2u;
            hash = (hash ^ color) * UINT32_C(16777619);
        }
    }
    free(frame);
    free(state);
    return hash;
}

int main(void) {
    unsigned colors = 0;
    const uint32_t sequence = run(1, &colors);
    assert(colors == 3);
    assert(run(1, &colors) == sequence);
    assert(run(0, &colors) != sequence);
    printf("120-frame hash: %08x\n", (unsigned)sequence);
}

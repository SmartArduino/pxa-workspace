// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PXA_NATIVE_EMULATOR_SERVICE 33028u
#define PXA_NATIVE_EMULATOR_OPEN 1u
#define PXA_NATIVE_EMULATOR_FRAME 1u
#define PXA_NATIVE_EMULATOR_ABI 1u
#define PXA_NATIVE_EMULATOR_APP "pxa-native-emulator-probe"
#define PXA_NATIVE_EMULATOR_FILE "peanut-gb.esp32-p4.pxn"
#define PXA_NATIVE_EMULATOR_WIDTH 160u
#define PXA_NATIVE_EMULATOR_HEIGHT 144u

enum pxa_emulator_backend {
    PXA_EMULATOR_AOT = 0,
    PXA_EMULATOR_STATIC = 1,
    PXA_EMULATOR_DYNAMIC = 2,
};

typedef struct {
    uint32_t buttons;  /* pressed bits, in DMG joypad order */
    uint32_t number;
    uint16_t pixels[PXA_NATIVE_EMULATOR_WIDTH * PXA_NATIVE_EMULATOR_HEIGHT];
} pxa_emulator_frame_t;

enum pxa_emulator_operation {
    PXA_EMULATOR_STATE_BYTES = 0,
    PXA_EMULATOR_RESET = 1,
    PXA_EMULATOR_STEP = 2,
};

/* ABI v1 has a single position-independent entry. State is zero-initialized
 * by the caller, with at least max_align_t alignment. The core borrows pixels
 * until STEP returns. It owns no Host handles, worker tasks or DMA buffers. */
typedef int32_t (*pxa_emulator_entry_t)(uint32_t, void *, pxa_emulator_frame_t *);
int32_t pxa_emulator_entry(uint32_t, void *, pxa_emulator_frame_t *);

#ifdef __cplusplus
}
#endif

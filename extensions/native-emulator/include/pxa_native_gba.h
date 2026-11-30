// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stddef.h>
#include <stdint.h>

#define PXA_NATIVE_GBA_APP "pxa-gba"
#define PXA_NATIVE_GBA_SERVICE 33029u
#define PXA_NATIVE_GBA_ABI 1u
#define PXA_NATIVE_GBA_IMAGE "gba.esp32-p4.pxn"
#define PXA_NATIVE_GBA_WIDTH 240u
#define PXA_NATIVE_GBA_HEIGHT 160u
#define PXA_NATIVE_GBA_AUDIO_RATE 32768u
#define PXA_NATIVE_GBA_AUDIO_CAPACITY 576u
#define PXA_NATIVE_GBA_PAGE_SIZE 32768u
#define PXA_NATIVE_GBA_ROM_MAX (32u * 1024u * 1024u)
#define PXA_NATIVE_GBA_BATTERY_SIZE (128u * 1024u)

enum {
    PXA_NATIVE_GBA_OPEN = 1,
    PXA_NATIVE_GBA_PROBE = 2,
    PXA_NATIVE_GBA_STEP = 1,
    PXA_NATIVE_GBA_BATTERY_READ = 2,
    PXA_NATIVE_GBA_BATTERY_WRITE = 3,
    PXA_NATIVE_GBA_AUTO = 0,
    PXA_NATIVE_GBA_STATIC = 1,
    PXA_NATIVE_GBA_DYNAMIC = 2,
    PXA_NATIVE_GBA_VIDEO = 1,
    PXA_NATIVE_GBA_AUDIO = 2,
};

/* Fixed wire layout. Buttons are active-high, in GBA KEYINPUT bit order.
 * Only the requested outputs are written. The operation borrows the packet
 * synchronously. Offsets, resource handles and pointers are absent here. */
typedef struct {
    uint16_t buttons;
    uint16_t outputs;
    uint32_t audio_frames;
    uint16_t pixels[PXA_NATIVE_GBA_WIDTH * PXA_NATIVE_GBA_HEIGHT];
    int16_t audio[PXA_NATIVE_GBA_AUDIO_CAPACITY * 2];
} pxa_native_gba_frame_t;

/* OPEN control payload, independently of the native compiler's layout. */
#define PXA_NATIVE_GBA_OPEN_BYTES 16u
#define PXA_NATIVE_GBA_OPEN_ROM_BYTES 4u
#define PXA_NATIVE_GBA_OPEN_ROM_HANDLE 8u

/* In-process Host/module ABI. The runtime resolves this table at open.
 * ROM pages are word-aligned, padded through their page end, and remain live
 * until another page is requested. */
typedef const uint8_t *(*pxa_gba_rom_page_fn)(void *context, uint32_t offset);
typedef struct {
    pxa_gba_rom_page_fn page;
    void *context;
    uint32_t rom_bytes;
    uint64_t unix_seconds;
} pxa_gba_cartridge_t;

typedef struct {
    uint32_t abi;
    uint32_t state_bytes;
    int32_t (*open)(void *state, const pxa_gba_cartridge_t *cartridge);
    int32_t (*step)(void *state, pxa_native_gba_frame_t *frame);
    uint8_t *(*battery)(void *state);
} pxa_gba_backend_t;

typedef void (*pxa_gba_query_fn)(pxa_gba_backend_t *out);
void pxa_gba_query_backend(pxa_gba_backend_t *out);

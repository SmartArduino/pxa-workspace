// SPDX-License-Identifier: Apache-2.0
#include "pxa_native_gba.h"

#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    FILE *file;
    uint32_t bytes, calls;
    _Alignas(4) uint8_t page[PXA_NATIVE_GBA_PAGE_SIZE];
} cartridge_t;

static const uint8_t *read_page(void *opaque, uint32_t offset) {
    cartridge_t *cartridge = opaque;
    if (offset >= cartridge->bytes || offset % PXA_NATIVE_GBA_PAGE_SIZE) return NULL;
    unsigned bytes = cartridge->bytes - offset;
    if (bytes > PXA_NATIVE_GBA_PAGE_SIZE) bytes = PXA_NATIVE_GBA_PAGE_SIZE;
    if (fseek(cartridge->file, offset, SEEK_SET) || fread(cartridge->page, 1, bytes, cartridge->file) != bytes)
        return NULL;
    if (bytes < PXA_NATIVE_GBA_PAGE_SIZE) memset(cartridge->page + bytes, 0, PXA_NATIVE_GBA_PAGE_SIZE - bytes);
    ++cartridge->calls;
    return cartridge->page;
}

static uint32_t hash(uint32_t value, const void *bytes, size_t count) {
    const uint8_t *p = bytes;
    while (count--) value = (value ^ *p++) * UINT32_C(16777619);
    return value;
}

int main(int argc, char **argv) {
    assert(argc == 3);
    const unsigned frames = (unsigned)strtoul(argv[2], NULL, 10);
    assert(frames);
    cartridge_t *cartridge = calloc(1, sizeof(*cartridge));
    assert(cartridge);
    cartridge->file = fopen(argv[1], "rb");
    assert(cartridge->file && !fseek(cartridge->file, 0, SEEK_END));
    const long bytes = ftell(cartridge->file);
    assert(bytes >= 192 && bytes <= PXA_NATIVE_GBA_ROM_MAX);
    cartridge->bytes = (uint32_t)bytes;

    pxa_gba_backend_t backend;
    pxa_gba_query_backend(&backend);
    assert(backend.abi == PXA_NATIVE_GBA_ABI && backend.state_bytes);
    const unsigned pages = (cartridge->bytes + PXA_NATIVE_GBA_PAGE_SIZE - 1u) / PXA_NATIVE_GBA_PAGE_SIZE;
    void *state = calloc(1, backend.state_bytes);
    pxa_native_gba_frame_t *frame = calloc(1, sizeof(*frame));
    assert(state && frame);
    const pxa_gba_cartridge_t source = {read_page, cartridge, cartridge->bytes, 1700000000};
    assert(backend.open(state, &source) == 0);
    assert(cartridge->calls == pages);
    uint8_t *backup = backend.battery(state);
    assert(backup[0] == 255 && backup[PXA_NATIVE_GBA_BATTERY_SIZE - 1] == 255);

    uint32_t video = UINT32_C(2166136261), audio = video;
    bool nonzero_audio = false, nonzero_video = false;
    for (unsigned n = 0; n < frames; ++n) {
        const bool skip = n == 1;
        const bool mute = n == 2;
        frame->buttons = n >= 12 ? 1 : 0;
        frame->outputs = (skip ? 0 : PXA_NATIVE_GBA_VIDEO) | (mute ? 0 : PXA_NATIVE_GBA_AUDIO);
        const uint32_t before = hash(0, frame->pixels, sizeof(frame->pixels));
        const uint32_t before_audio = hash(0, frame->audio, sizeof(frame->audio));
        assert(backend.step(state, frame) == 0);
        assert(frame->audio_frames <= PXA_NATIVE_GBA_AUDIO_CAPACITY);
        if (skip) assert(hash(0, frame->pixels, sizeof(frame->pixels)) == before);
        if (mute) assert(!frame->audio_frames && hash(0, frame->audio, sizeof(frame->audio)) == before_audio);
        video = hash(video, frame->pixels, sizeof(frame->pixels));
        audio = hash(audio, frame->audio, frame->audio_frames * 2 * sizeof(*frame->audio));
        for (size_t i = 0; i < sizeof(frame->pixels) / sizeof(*frame->pixels); ++i)
            nonzero_video |= frame->pixels[i] != 0;
        for (size_t i = 0; i < frame->audio_frames * 2u; ++i)
            nonzero_audio |= frame->audio[i] != 0;
    }
    assert(nonzero_video);
    printf("frames=%u rom_bytes=%u page_reads=%u state_bytes=%u video=%08x audio=%08x signal=%u\n",
        frames, cartridge->bytes, cartridge->calls, backend.state_bytes, video, audio, (unsigned)nonzero_audio);
    free(frame);
    free(state);
    fclose(cartridge->file);
    free(cartridge);
}

// SPDX-License-Identifier: Apache-2.0
#include "pxa.h"
#include "pxa_clock.h"
#include "pxa_native_emulator.h"
#include "pxa_surface.h"
#include "pxa_window.h"

#include <stdio.h>
#include <stdlib.h>
#include <time.h>

enum {
    FRAME_COUNT = 120,
    SURFACE_TOKEN = 1,
    LAYER_TOKEN = 2,
    MODE_TOKEN_BASE = 10,
};

static pxa_emulator_frame_t frame;
static uint64_t display;
static uint64_t emulator;
static uint64_t display_frame;
static uint64_t started_us;
static uint64_t first_frame_us;
static uint32_t samples[FRAME_COUNT];
static uint32_t output_hash;
static unsigned mode;
static unsigned sample_count;
static unsigned submitted;
static void *aot_state;
static int foreground;
static int ready;
static int finished;

static uint64_t now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

static void log_error(const char *stage, int32_t status) {
    char line[100];
    snprintf(line, sizeof(line), "EMU-PROBE error mode=%u stage=%s status=%d",
             mode, stage, (int)status);
    (void)pxa_log_write(PXA_LOG_LEVEL_WARN, line);
}

static void stop_clock(void) {
    ready = 0;
    finished = 1;
    (void)pxa_clock_set_period(0);
}

static void start_backend(void) {
    sample_count = 0;
    submitted = 0;
    first_frame_us = 0;
    output_hash = UINT32_C(2166136261);
    pxa_zero(&frame, sizeof(frame));
    started_us = now_us();
    if (mode == PXA_EMULATOR_AOT) {
        int32_t size = pxa_emulator_entry(PXA_EMULATOR_STATE_BYTES, NULL, NULL);
        aot_state = size > 0 ? calloc(1, (size_t)size) : NULL;
        if (!aot_state || pxa_emulator_entry(PXA_EMULATOR_RESET, aot_state, NULL) != 0) {
            log_error("aot-reset", PXA_STATUS_RESOURCE_LIMIT);
            stop_clock();
            return;
        }
        ready = 1;
    } else {
        const uint8_t request[] = {PXA_NATIVE_EMULATOR_ABI, (uint8_t)mode};
        const int32_t status = pxa_control_call(
            PXA_NATIVE_EMULATOR_SERVICE, PXA_NATIVE_EMULATOR_OPEN, MODE_TOKEN_BASE + mode,
            request, sizeof(request));
        if (status != PXA_STATUS_OK) {
            log_error("native-open", status);
            stop_clock();
        }
    }
}

static void advance_backend(void) {
    ready = 0;
    if (mode == PXA_EMULATOR_DYNAMIC) {
        /* Keep the final session until application stop, where the runtime
         * reclaims the owner handle even if its stop callback is skipped. */
        stop_clock();
        return;
    }
    if (emulator != 0) {
        pxa_close_handle(emulator);
        emulator = 0;
    }
    free(aot_state);
    aot_state = NULL;
    ++mode;
    start_backend();
}

static int compare_samples(const void *left, const void *right) {
    const uint32_t lhs = *(const uint32_t *)left;
    const uint32_t rhs = *(const uint32_t *)right;
    return (lhs > rhs) - (lhs < rhs);
}

static void tick(void) {
    const uint64_t start = now_us();
    frame.buttons = (sample_count / 30u) % 2u ? 0x10u : 0u;
    const int32_t status = mode == PXA_EMULATOR_AOT
        ? pxa_emulator_entry(PXA_EMULATOR_STEP, aot_state, &frame)
        : pxa_io(emulator, PXA_NATIVE_EMULATOR_FRAME, (uint8_t *)&frame, sizeof(frame));
    const uint64_t end = now_us();
    if (status != PXA_STATUS_OK || frame.number != sample_count + 1u) {
        log_error("step", status);
        stop_clock();
        return;
    }
    samples[sample_count++] = (uint32_t)(end - start);
    if (sample_count == 1) first_frame_us = end - started_us;
    for (unsigned n = 0; n < sizeof(frame.pixels) / sizeof(frame.pixels[0]); ++n)
        output_hash = (output_hash ^ frame.pixels[n]) * UINT32_C(16777619);

    if (pxa_surface_write_frame(display, (uint8_t *)frame.pixels,
                                sizeof(frame.pixels)) >= 0) {
        uint8_t packet[PXA_HEADER_BYTES + 20u];
        uint32_t bytes;
        if (pxa_surface_build_queue_frame(packet, sizeof(packet), display,
                                          ++display_frame, NULL, 0, &bytes) &&
            pxa_control_packet(packet, bytes) == PXA_STATUS_OK) ++submitted;
    }
    if (sample_count == FRAME_COUNT) {
        qsort(samples, FRAME_COUNT, sizeof(samples[0]), compare_samples);
        char line[182];
        snprintf(line, sizeof(line), "EMU-PROBE mode=%u frames=%u submitted=%u hash=%08x"
            " first_us=%llu p50_us=%u p95_us=%u max_us=%u",
            mode, sample_count, submitted, (unsigned)output_hash,
            (unsigned long long)first_frame_us, (unsigned)samples[FRAME_COUNT / 2u - 1u],
            (unsigned)samples[FRAME_COUNT * 95u / 100u - 1u],
            (unsigned)samples[FRAME_COUNT - 1u]);
        pxa_log_write(PXA_LOG_LEVEL_INFO, line);
        advance_backend();
    }
}

int32_t pxa_app_start(const uint8_t *config, uint32_t size) {
    (void)config;
    (void)size;
    (void)pxa_window_fullscreen();
    uint8_t packet[PXA_HEADER_BYTES + 8u];
    uint32_t bytes;
    const pxa_surface_desc_t surface = {PXA_NATIVE_EMULATOR_WIDTH,
        PXA_NATIVE_EMULATOR_HEIGHT, PXA_SURFACE_RGB565, 2, 0};
    if (!pxa_surface_build_create(packet, sizeof(packet), SURFACE_TOKEN, surface, &bytes))
        return PXA_STATUS_INVALID_ARGUMENT;
    return pxa_control_packet(packet, bytes);
}

static void set_layer(void) {
    /* Let the board center the integer-scaled layer at its final size. */
    uint8_t packet[PXA_HEADER_BYTES + 24u];
    uint32_t bytes;
    if (!pxa_surface_build_configure_layer(packet, sizeof(packet), LAYER_TOKEN, display,
            0, 0, PXA_NATIVE_EMULATOR_WIDTH, PXA_NATIVE_EMULATOR_HEIGHT, 0, 1, &bytes) ||
        pxa_control_packet(packet, bytes) != PXA_STATUS_OK) {
        log_error("surface-layer", PXA_STATUS_UNAVAILABLE);
        stop_clock();
    }
}

int32_t pxa_app_on_event(const uint8_t *data, uint32_t size) {
    pxa_event_t event;
    if (!pxa_parse_event(data, size, &event)) return PXA_EVENT_UNHANDLED;
    uint8_t state;
    uint64_t timestamp;
    pxa_surface_create_result_t result;
    int32_t status;
    if (pxa_lifecycle_parse(&event, &state)) {
        foreground = state == PXA_SYSTEM_LIFECYCLE_FOREGROUND;
    } else if (pxa_surface_parse_create(&event, SURFACE_TOKEN, &result)) {
        if (result.status == PXA_STATUS_OK &&
            result.frame_bytes == sizeof(frame.pixels)) {
            display = result.handle;
            set_layer();
        } else {
            log_error("surface-create", result.status);
            stop_clock();
        }
    } else if (pxa_surface_parse_status(&event, LAYER_TOKEN, PXA_SURFACE_CONFIGURE_LAYER, &status)) {
        if (status == PXA_STATUS_OK && !finished) {
            start_backend();
            if (!finished && pxa_clock_set_period(16) != PXA_STATUS_OK)
                stop_clock();
        } else {
            log_error("surface-layer-result", status);
            stop_clock();
        }
    } else if (event.service == PXA_NATIVE_EMULATOR_SERVICE &&
               event.opcode == PXA_NATIVE_EMULATOR_OPEN &&
               event.token == MODE_TOKEN_BASE + mode && event.payload_size >= 4) {
        status = (int32_t)pxa_load_u32(event.payload);
        if (status == PXA_STATUS_OK && event.payload_size == 12) {
            emulator = pxa_load_u64(event.payload + 4);
            ready = 1;
        } else {
            log_error("native-open-result", status);
            stop_clock();
        }
    } else if (pxa_clock_parse_tick(&event, &timestamp)) {
        if (foreground && ready) tick();
    } else {
        return PXA_EVENT_UNHANDLED;
    }
    return PXA_EVENT_HANDLED;
}

void pxa_app_stop(uint32_t reason) {
    (void)reason;
    free(aot_state);
    aot_state = NULL;
}

// SPDX-License-Identifier: Apache-2.0
#include "hogp.h"
#include "pxa_bluetooth.h"
#include "radio.h"

#include <stdlib.h>
#include <string.h>
#include "esp_log.h"
#include "freertos/FreeRTOS.h"

#if CONFIG_IDF_TARGET_ESP32P4 && CONFIG_SPIRAM
#include "esp_heap_caps.h"
#endif

enum { REPORT_LIMIT = 8, STATE_LIMIT = 16, CONNECTED = 1u << 31 };
typedef enum { CHARACTERISTICS, SECURITY, MAP, DESCRIPTORS, REFERENCE, SUBSCRIBE, READY } stage_t;

typedef struct {
    uint16_t handle, end, reference, cccd;
    uint8_t id;
    bool subscribed;
    pxa_bt_gamepad_input_t input;
} report_t;

static struct {
    const pxa_hogp_ops_t *ops;
    pxa_hid_gamepad_t map;
    uint8_t map_bytes[PXA_HID_MAP_MAX];
    size_t length;
    uint16_t service_end, map_handle;
    report_t reports[REPORT_LIMIT];
    unsigned count, index, subscribed;
    stage_t stage;
} *hid;

static portMUX_TYPE state_lock = portMUX_INITIALIZER_UNLOCKED;
static pxa_bt_gamepad_input_t states[STATE_LIMIT], latest;
static unsigned head, count;

static void publish(bool connected, const pxa_bt_gamepad_input_t *input)
{
    pxa_bt_gamepad_input_t state = *input;
    if (connected) state.buttons |= CONNECTED;
    portENTER_CRITICAL(&state_lock);
    if (latest.buttons != state.buttons || latest.stick_buttons != state.stick_buttons ||
        latest.sticks != state.sticks) {
        if (!connected || count == STATE_LIMIT) count = 0;
        // Queue complete snapshots so delayed button edges keep their analog
        // samples. Intermediate analog-only updates can use the latest state.
        states[(head + count++) % STATE_LIMIT] = state;
    }
    latest = state;
    portEXIT_CRITICAL(&state_lock);
}

bool pxa_bluetooth_gamepad_state(pxa_bt_gamepad_input_t *input, bool *connected)
{
    portENTER_CRITICAL(&state_lock);
    bool queued = count != 0;
    *input = latest;
    if (queued) {
        *input = states[head];
        head = (head + 1) % STATE_LIMIT;
        --count;
    }
    portEXIT_CRITICAL(&state_lock);
    *connected = (input->buttons & CONNECTED) != 0;
    input->buttons &= ~CONNECTED;
    return queued;
}

void pxa_hogp_reset(void)
{
    publish(false, &(pxa_bt_gamepad_input_t){0});
    free(hid);
    hid = NULL;
}

static void setup_failed(void)
{
    ESP_LOGW("pxa_hogp", "HID setup failed at stage %u", (unsigned)hid->stage);
    pxa_bt_radio_input_changed(PXSYS_BT_INPUT_FAILED);
    pxa_hogp_reset();
}

bool pxa_hogp_begin(const pxa_hogp_ops_t *ops, uint16_t service_end)
{
    pxa_hogp_reset();
#if CONFIG_IDF_TARGET_ESP32P4 && CONFIG_SPIRAM
    hid = heap_caps_calloc(1, sizeof(*hid), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#else
    hid = calloc(1, sizeof(*hid));
#endif
    if (!hid) {
        pxa_bt_radio_input_changed(PXSYS_BT_INPUT_FAILED);
        return false;
    }
    hid->ops = ops;
    hid->service_end = service_end;
    return true;
}

void pxa_hogp_characteristic(uint16_t uuid, uint16_t definition, uint16_t value, bool notify)
{
    if (!hid || hid->stage != CHARACTERISTICS) return;
    if (hid->count) {
        report_t *previous = &hid->reports[hid->count - 1];
        if (definition > previous->handle && definition <= previous->end)
            previous->end = definition - 1;
    }
    if (uuid == HOGP_MAP) hid->map_handle = value;
    if (uuid == HOGP_REPORT && notify && hid->count < REPORT_LIMIT)
        hid->reports[hid->count++] = (report_t){ .handle = value, .end = hid->service_end };
}

void pxa_hogp_characteristics_done(bool ok)
{
    if (!hid || hid->stage != CHARACTERISTICS) return;
    if (!ok) {
        setup_failed();
        return;
    }
    if (!hid->map_handle || !hid->count) {
        pxa_bt_radio_input_changed(PXSYS_BT_INPUT_UNSUPPORTED);
        pxa_hogp_reset();
        return;
    }
    hid->stage = SECURITY;
    if (!hid->ops->secure()) setup_failed();
}

void pxa_hogp_secured(bool ok)
{
    if (!hid || hid->stage != SECURITY) return;
    hid->stage = MAP;
    if (!ok || !hid->ops->read(hid->map_handle, true)) setup_failed();
}

static void publish_reports(void)
{
    pxa_bt_gamepad_input_t input = {0};
    for (unsigned i = 0; i < hid->count; ++i) {
        const pxa_bt_gamepad_input_t *report = &hid->reports[i].input;
        input.buttons |= report->buttons;
        input.stick_buttons |= report->stick_buttons;
        for (unsigned stick = 0; stick < 2; ++stick)
            if (report->sticks & (1u << stick))
                memcpy(input.axes + 2 * stick, report->axes + 2 * stick, 2 * sizeof(int16_t));
        input.sticks |= report->sticks;
    }
    publish(true, &input);
}

static void next_report(void)
{
    while (hid->index < hid->count) {
        report_t *report = &hid->reports[hid->index];
        hid->stage = DESCRIPTORS;
        if (report->end > report->handle && hid->ops->descriptors(report->handle, report->end))
            return;
        ++hid->index;
    }
    if (hid->subscribed) {
        hid->stage = READY;
        publish_reports();
        pxa_bt_radio_input_changed(PXSYS_BT_INPUT_READY);
        if (hid->ops->ready) hid->ops->ready();
        ESP_LOGI("pxa_hogp", "BLE gamepad ready (%u input reports)", hid->subscribed);
    } else {
        setup_failed();
    }
}

void pxa_hogp_read(uint16_t handle, const uint8_t *data, size_t length, bool complete)
{
    if (!hid) return;
    if (hid->stage == MAP && handle == hid->map_handle) {
        if (length > sizeof(hid->map_bytes) - hid->length ||
            (!data && (length || !complete))) {
            setup_failed();
            return;
        }
        if (length) {
            memcpy(hid->map_bytes + hid->length, data, length);
            hid->length += length;
        }
        if (!complete) return;
        if (!pxa_hid_gamepad_parse(&hid->map, hid->map_bytes, hid->length)) {
            ESP_LOGW("pxa_hogp", "Unsupported HID Report Map (%u bytes)", (unsigned)hid->length);
            pxa_bt_radio_input_changed(PXSYS_BT_INPUT_UNSUPPORTED);
            pxa_hogp_reset();
            return;
        }
#ifdef ESP_PLATFORM
        ESP_LOGI("pxa_hogp", "Gamepad HID Report Map (%u bytes)", (unsigned)hid->length);
        ESP_LOG_BUFFER_HEX("pxa_hogp", hid->map_bytes, hid->length);
#endif
        next_report();
    } else if (hid->stage == REFERENCE) {
        report_t *report = &hid->reports[hid->index];
        if (handle != report->reference) return;
        if (complete && data && length == 2 && data[1] == 1 &&
            pxa_hid_gamepad_has_report(&hid->map, data[0])) {
            report->id = data[0];
            hid->stage = SUBSCRIBE;
            if (hid->ops->subscribe(report->handle, report->cccd)) return;
        }
        ++hid->index;
        next_report();
    }
}

void pxa_hogp_descriptor(uint16_t uuid, uint16_t handle)
{
    if (!hid || hid->stage != DESCRIPTORS) return;
    report_t *report = &hid->reports[hid->index];
    if (uuid == HOGP_CCCD) report->cccd = handle;
    if (uuid == HOGP_REFERENCE) report->reference = handle;
}

void pxa_hogp_descriptors_done(bool ok)
{
    if (!hid || hid->stage != DESCRIPTORS) return;
    report_t *report = &hid->reports[hid->index];
    if (ok && report->reference && report->cccd) {
        hid->stage = REFERENCE;
        if (hid->ops->read(report->reference, false)) return;
    }
    ++hid->index;
    next_report();
}

void pxa_hogp_subscribed(bool ok)
{
    if (!hid || hid->stage != SUBSCRIBE) return;
    hid->reports[hid->index++].subscribed = ok;
    hid->subscribed += ok;
    next_report();
}

void pxa_hogp_input(uint16_t handle, const uint8_t *data, size_t length)
{
    if (!hid) return;
    for (unsigned i = 0; i < hid->count; ++i) {
        report_t *report = &hid->reports[i];
        if (report->subscribed && report->handle == handle)
            (void)pxa_hid_gamepad_decode(&hid->map, report->id, data, length, &report->input);
    }
    if (hid->stage == READY) publish_reports();
}

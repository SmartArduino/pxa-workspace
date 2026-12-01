#include "pxa_bluetooth.h"
#include "radio.h"

#include <limits.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

/* No RTOS object or radio is created at boot. The short-lived command task
 * serializes IDF calls. GAP callbacks only update a bounded snapshot. */
static portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;
static pxsys_bt_snapshot_t state = { .generation = 1 };
static pxsys_bt_device_t *devices;
static uint32_t serial, lease, radio_token;
static uint8_t scan_transport;
static bool worker_running, power_pending, scan_pending, cancel_pending;
/* Board status publishers need only one byte, independently of the result cache. */
static atomic_bool powered;
static bool target_on;

static void changed(void)
{
    if (++state.generation == 0) ++state.generation;
}

static pxsys_status_t status_of(esp_err_t err)
{
    switch (err) {
    case ESP_OK: return PXSYS_STATUS_OK;
    case ESP_ERR_INVALID_ARG: return PXSYS_STATUS_INVALID_ARGUMENT;
    case ESP_ERR_INVALID_STATE: return PXSYS_STATUS_BAD_STATE;
    case ESP_ERR_NO_MEM: return PXSYS_STATUS_NO_MEMORY;
    case ESP_ERR_TIMEOUT: return PXSYS_STATUS_TIMEOUT;
    case ESP_ERR_NOT_SUPPORTED: return PXSYS_STATUS_UNSUPPORTED;
    default: return PXSYS_STATUS_UNAVAILABLE;
    }
}

/* A released session can still have an IDF cancellation callback in flight.
 * Only the matching owner can publish results or discard the current cache. */
static pxsys_bt_device_t *release_lease(void)
{
    pxsys_bt_device_t *previous = devices;
    devices = NULL;
    state.count = 0;
    state.scanning = 0;
    state.session = lease = 0;
    scan_pending = false;
    if (radio_token) cancel_pending = true;
    changed();
    return previous;
}

void pxa_bt_radio_scan_done(uint32_t token, esp_err_t result)
{
    portENTER_CRITICAL(&lock);
    if (token && radio_token == token) {
        radio_token = 0;
        cancel_pending = false;
        if (lease == token) {
            state.scanning = 0;
            state.session = 0;
            state.last_error = status_of(result);
            changed();
        }
    }
    portEXIT_CRITICAL(&lock);
}

/* The name belongs to the GAP callback. Validate a bounded prefix in-place
 * and copy it only when it changes. Leave malformed/unknown names unnamed. */
static size_t display_name_length(const uint8_t *name, size_t length)
{
    if (!name) return 0;
    const size_t max = sizeof(((pxsys_bt_device_t *)0)->name) - 1;
    size_t n = length < max ? length : max;
    if (length > max) {
        while (n && (name[n] & 0xc0) == 0x80) --n;
    }
    const uint8_t *nul = memchr(name, 0, n);
    if (nul) n = (size_t)(nul - name);
    return pxsys_display_text_validate(pxsys_string((const char *)name, n), max) ? n : 0;
}

/* Keep named devices visible in crowded scans. Within a class prefer a
 * stronger signal with 8 dB hysteresis to avoid churning stable row slots. */
static int discovery_priority(bool named, int8_t rssi)
{
    return (named ? 512 : 0) + rssi;
}

void pxa_bt_radio_result(uint32_t token, uint8_t transport, const uint8_t address[6],
                         uint8_t type, int8_t rssi, const uint8_t *name, size_t length)
{
    /* The HCI report uses 127 for unavailable RSSI. */
    if (rssi == INT8_MAX) rssi = INT8_MIN;
    size_t size = display_name_length(name, length);
    portENTER_CRITICAL(&lock);
    if (state.session == token && state.scanning && transport == scan_transport) {
        size_t i = 0;
        for (; i < state.count; ++i) {
            if (devices[i].address_type == type && !memcmp(devices[i].address, address, 6)) break;
        }
        bool is_new = i == state.count;
        if (is_new && i == PXSYS_BT_DEVICE_MAX) {
            size_t weakest = 0;
            int lowest = discovery_priority(devices[0].name[0], devices[0].rssi);
            for (size_t j = 1; j < state.count; ++j) {
                int priority = discovery_priority(devices[j].name[0], devices[j].rssi);
                if (priority < lowest) {
                    lowest = priority;
                    weakest = j;
                }
            }
            if (discovery_priority(size != 0, rssi) >= lowest + 8) i = weakest;
        }
        if (i < PXSYS_BT_DEVICE_MAX) {
            pxsys_bt_device_t *d = &devices[i];
            bool dirty = is_new;
            if (is_new) {
                memset(d, 0, sizeof(*d));
                memcpy(d->address, address, 6);
                d->address_type = type;
                d->transport = transport;
                d->rssi = rssi;
                if (i == state.count) ++state.count;
            }
            if (size && (strncmp(d->name, (const char *)name, size) || d->name[size])) {
                memcpy(d->name, name, size);
                d->name[size] = 0;
                dirty = true;
            }
            if (rssi != INT8_MIN && (d->rssi == INT8_MIN || abs(rssi - d->rssi) >= 4)) {
                d->rssi = rssi;
                dirty = true;
            }
            if (dirty) changed();
        }
    }
    portEXIT_CRITICAL(&lock);
}

static void worker(void *arg)
{
    (void)arg;
    for (;;) {
        enum { POWER, CANCEL, SCAN } op;
        bool on = false, already_set = false;
        uint32_t token = 0;
        uint8_t transport = 0;
        portENTER_CRITICAL(&lock);
        if (power_pending) {
            op = POWER;
            on = target_on;
            already_set = atomic_load_explicit(&powered, memory_order_relaxed) == on;
            power_pending = false;
            if (!on) cancel_pending = false; /* power(false) drains scanning */
        } else if (cancel_pending) {
            op = CANCEL;
            cancel_pending = false;
            token = radio_token;
        } else if (scan_pending) {
            op = SCAN;
            scan_pending = false;
            token = radio_token = lease;
            transport = scan_transport;
        } else {
            worker_running = false;
            portEXIT_CRITICAL(&lock);
            break;
        }
        portEXIT_CRITICAL(&lock);

        if (op == POWER) {
            esp_err_t err = already_set ? ESP_OK : pxa_bt_radio_power(on);
            bool active = already_set ? on : pxa_bt_radio_is_on();
            portENTER_CRITICAL(&lock);
            atomic_store_explicit(&powered, active, memory_order_relaxed);
            if (!power_pending) {
                target_on = active;
                state.power = active ? PXSYS_BT_ON : PXSYS_BT_OFF;
            }
            if (!active) radio_token = 0;
            state.last_error = status_of(err);
            changed();
            portEXIT_CRITICAL(&lock);
        } else if (op == CANCEL) {
            esp_err_t err = pxa_bt_radio_cancel();
            if (err == ESP_OK) {
                pxa_bt_radio_scan_done(token, ESP_OK);
            } else {
                portENTER_CRITICAL(&lock);
                state.last_error = status_of(err);
                changed();
                portEXIT_CRITICAL(&lock);
            }
        } else {
            esp_err_t err = pxa_bt_radio_scan(transport, 8, token);
            if (err != ESP_OK) pxa_bt_radio_scan_done(token, err);
        }
    }
    vTaskDelete(NULL);
}

static pxsys_status_t dispatch(void)
{
    portENTER_CRITICAL(&lock);
    bool launch = !worker_running && (power_pending || cancel_pending || scan_pending);
    if (launch) worker_running = true;
    portEXIT_CRITICAL(&lock);
    if (!launch || xTaskCreate(worker, "pxa_bt", 4096, NULL, 4, NULL) == pdPASS)
        return PXSYS_STATUS_OK;

    portENTER_CRITICAL(&lock);
    worker_running = false;
    power_pending = false;
    target_on = atomic_load_explicit(&powered, memory_order_relaxed);
    state.power = target_on ? PXSYS_BT_ON : PXSYS_BT_OFF;
    if (scan_pending) {
        state.scanning = 0;
        state.session = 0;
        scan_pending = false;
    }
    state.last_error = PXSYS_STATUS_NO_MEMORY;
    changed();
    portEXIT_CRITICAL(&lock);
    return PXSYS_STATUS_NO_MEMORY;
}

pxsys_status_t pxa_bluetooth_set_toggle(void *context, pxsys_toggle_control_t control, uint8_t enabled)
{
    (void)context;
    if (control != PXSYS_TOGGLE_BLUETOOTH) return PXSYS_STATUS_UNSUPPORTED;
    if (enabled > 1) return PXSYS_STATUS_INVALID_ARGUMENT;
    pxsys_bt_device_t *released = NULL;
    portENTER_CRITICAL(&lock);
    if (target_on != !!enabled) {
        target_on = enabled;
        if (!enabled) released = release_lease();
        state.power = enabled ? PXSYS_BT_STARTING : PXSYS_BT_STOPPING;
        state.last_error = PXSYS_STATUS_OK;
        power_pending = true;
        changed();
    }
    portEXIT_CRITICAL(&lock);
    free(released);
    return dispatch();
}

static pxsys_status_t scan_start(void *context, uint8_t transport, uint32_t *token)
{
    (void)context;
    if (!token) return PXSYS_STATUS_INVALID_ARGUMENT;
    *token = 0;
    if (transport != PXSYS_BT_LE && transport != PXSYS_BT_CLASSIC) return PXSYS_STATUS_INVALID_ARGUMENT;
    if (!(transport & pxa_bt_radio_capabilities())) return PXSYS_STATUS_UNSUPPORTED;
    pxsys_bt_device_t *cache = NULL;
    pxsys_status_t result = PXSYS_STATUS_OK;
    portENTER_CRITICAL(&lock);
    if (state.power == PXSYS_BT_ON && !state.scanning && !radio_token && !devices) {
        portEXIT_CRITICAL(&lock);
        cache = malloc(PXSYS_BT_DEVICE_MAX * sizeof(*cache));
        if (!cache) return PXSYS_STATUS_NO_MEMORY;
        portENTER_CRITICAL(&lock);
    }
    if (state.power != PXSYS_BT_ON) result = PXSYS_STATUS_BAD_STATE;
    else if (state.scanning || radio_token) result = PXSYS_STATUS_BUSY;
    else {
        if (!devices) {
            devices = cache;
            cache = NULL;
        }
        if (++serial == 0) ++serial;
        *token = lease = state.session = serial;
        scan_pending = true;
        scan_transport = transport;
        state.scanning = 1;
        state.count = 0;
        state.last_error = PXSYS_STATUS_OK;
        changed();
    }
    portEXIT_CRITICAL(&lock);
    free(cache);
    if (result == PXSYS_STATUS_OK && (result = dispatch()) != PXSYS_STATUS_OK) {
        portENTER_CRITICAL(&lock);
        cache = lease == *token ? release_lease() : NULL;
        portEXIT_CRITICAL(&lock);
        free(cache);
        *token = 0;
    }
    return result;
}

static void scan_stop(void *context, uint32_t token)
{
    (void)context;
    if (!token) return;
    portENTER_CRITICAL(&lock);
    pxsys_bt_device_t *previous = token == lease ? release_lease() : NULL;
    portEXIT_CRITICAL(&lock);
    free(previous);
    (void)dispatch();
}

static pxsys_status_t read_cache(uint32_t owner, uint32_t generation,
                                 pxsys_bt_snapshot_t *snapshot, size_t first,
                                 pxsys_bt_device_t *output, size_t capacity)
{
    if (!snapshot) return PXSYS_STATUS_INVALID_ARGUMENT;
    portENTER_CRITICAL(&lock);
    if (owner && lease != owner) {
        portEXIT_CRITICAL(&lock);
        return PXSYS_STATUS_NOT_FOUND;
    }
    *snapshot = state;
    if (generation != state.generation && output && first < state.count && capacity) {
        size_t remaining = state.count - first;
        size_t count = capacity < remaining ? capacity : remaining;
        memcpy(output, devices + first, count * sizeof(*devices));
    }
    portEXIT_CRITICAL(&lock);
    snapshot->capabilities = pxa_bt_radio_capabilities();
    return PXSYS_STATUS_OK;
}

static void read_snapshot(void *context, uint32_t generation, pxsys_bt_snapshot_t *snapshot,
                          pxsys_bt_device_t *output, size_t capacity)
{
    (void)context;
    (void)read_cache(0, generation, snapshot, 0, output, capacity);
}

static pxsys_status_t read_session(void *context, uint32_t token, uint32_t generation,
                                   pxsys_bt_snapshot_t *snapshot, size_t first,
                                   pxsys_bt_device_t *output, size_t capacity)
{
    (void)context;
    if (!token) return PXSYS_STATUS_INVALID_ARGUMENT;
    return read_cache(token, generation, snapshot, first, output, capacity);
}

const pxsys_bt_provider_t *pxa_bluetooth_provider(void)
{
    static const pxsys_bt_provider_t provider = {
        .read = read_snapshot, .scan_start = scan_start, .scan_stop = scan_stop,
        .read_session = read_session
    };
    return &provider;
}

void pxa_bluetooth_update_status(pxsys_system_status_snapshot_t *snapshot)
{
    snapshot->bluetooth_supported = 1;
    snapshot->bluetooth_enabled = atomic_load_explicit(&powered, memory_order_relaxed);
}

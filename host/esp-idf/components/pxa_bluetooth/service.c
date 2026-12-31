#include "pxa_bluetooth.h"
#include "radio.h"
#include "identity_io.h"

#include <limits.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"

/* No RTOS object or radio is created at boot. The short-lived command task
 * serializes IDF calls. GAP callbacks only update a bounded snapshot. */
static portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;
static pxsys_bt_snapshot_t state = { .generation = 1, .identity_generation = 1 };
static pxsys_bt_device_t *devices;
static uint32_t serial, lease, radio_token;
static uint8_t scan_transport;
static bool worker_running, power_pending, scan_pending, cancel_pending;
/* Board status publishers need only one byte, independently of the result cache. */
static atomic_bool powered;
static bool target_on;
static pxa_bt_preferences_t preferences;
static bool preferences_dirty;
static TickType_t reconnect_start, reconnect_delay;
/* The current connection attempt is the automatic one to the saved gamepad.
 * It gives way to a person who looks for a device. */
static bool automatic_link;
#define AUTOMATIC_LINK_STOP_MS 3000
#define CHOOSE_DEVICE_MS 30000
#ifndef PXA_BT_PRODUCT_NAME
#define PXA_BT_PRODUCT_NAME "PXA"
#endif
_Static_assert(sizeof(PXA_BT_PRODUCT_NAME) <= PXSYS_BT_NAME_MAX, "Bluetooth product name too long");
static pxsys_bt_identity_t identity = { .name = PXA_BT_PRODUCT_NAME };
static bool name_loaded;
typedef enum { NO_COMMAND, LOAD_NAME, SAVE_NAME, VISIBILITY, CONNECT, DISCONNECT } peer_op_t;
typedef struct {
    peer_op_t op;
    uint8_t transports;
    uint16_t seconds;
    uint8_t address[6], type;
    uint8_t previous_link;
    bool background;
    char name[PXSYS_BT_NAME_MAX];
} peer_command_t;
static peer_command_t queued_peer;
static TickType_t window_start, window_length;
static TickType_t connect_start;
static TaskHandle_t waiting_worker;
static pxsys_status_t dispatch(void);

static void identity_changed(void)
{
    if (++state.identity_generation == 0) ++state.identity_generation;
}

static TickType_t remaining_ticks(TickType_t start, TickType_t length)
{
    const TickType_t elapsed = xTaskGetTickCount() - start;
    return elapsed < length ? length - elapsed : 0;
}

static TickType_t window_remaining(void)
{
    return remaining_ticks(window_start, window_length);
}

static void wake_worker(void)
{
    if (waiting_worker) xTaskNotifyGive(waiting_worker);
}

static void changed(void)
{
    if (++state.generation == 0) ++state.generation;
}

/* A new scan waits until the radio has given up the automatic connection. */
static bool scan_waits(void)
{
    return scan_pending && automatic_link &&
           (identity.link_state == PXSYS_BT_LINK_CONNECTING ||
            identity.link_state == PXSYS_BT_LINK_DISCONNECTING);
}

static void reject_scan(pxsys_status_t reason)
{
    scan_pending = false;
    state.scanning = 0;
    state.session = 0;
    state.last_error = reason;
    changed();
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

/* Called only by the command worker. Reading a missing preference is harmless. */
static esp_err_t load_name(void)
{
    if (name_loaded) return ESP_OK;
    char name[PXSYS_BT_NAME_MAX] = PXA_BT_PRODUCT_NAME;
    esp_err_t err = pxa_bt_load_name(name);
    portENTER_CRITICAL(&lock);
    if (err == ESP_OK) memcpy(identity.name, name, sizeof(name));
    name_loaded = true;
    identity_changed();
    portEXIT_CRITICAL(&lock);
    return err;
}

static void run_peer(const peer_command_t *cmd)
{
    const bool active = atomic_load_explicit(&powered, memory_order_relaxed);
    esp_err_t err = ESP_OK;
    esp_err_t resume = ESP_OK;
    bool name_saved = false;
    if (cmd->op == LOAD_NAME) {
        err = load_name();
    } else if (cmd->op == SAVE_NAME) {
        const bool apply = active && pxa_bt_radio_visibility_capabilities();
        portENTER_CRITICAL(&lock);
        uint8_t mask = identity.discoverable_transports;
        portEXIT_CRITICAL(&lock);
        if (mask) err = pxa_bt_radio_set_visible(0);
        bool paused = mask && err == ESP_OK;
        if (apply && err == ESP_OK) err = pxa_bt_radio_set_name(cmd->name);
        if (err == ESP_OK) {
            err = pxa_bt_save_name(cmd->name);
            name_saved = err == ESP_OK;
            if (err != ESP_OK && apply) (void)pxa_bt_radio_set_name(identity.name);
        }
        if (paused) {
            portENTER_CRITICAL(&lock);
            bool reopen = target_on && identity.link_state == PXSYS_BT_LINK_IDLE && window_remaining();
            portEXIT_CRITICAL(&lock);
            if (reopen) resume = pxa_bt_radio_set_visible(mask);
            if (!reopen || resume != ESP_OK) {
                portENTER_CRITICAL(&lock);
                identity.discoverable_transports = 0;
                window_length = 0;
                portEXIT_CRITICAL(&lock);
            }
        }
    } else if (!active) {
        err = ESP_ERR_INVALID_STATE;
    } else if (cmd->op == VISIBILITY) {
        if (cmd->transports) err = pxa_bt_radio_set_name(identity.name);
        if (err == ESP_OK) err = pxa_bt_radio_set_visible(cmd->transports);
    } else if (cmd->op == CONNECT) {
        portENTER_CRITICAL(&lock);
        const bool ready = target_on && radio_token == 0;
        portEXIT_CRITICAL(&lock);
        err = ready ? pxa_bt_radio_connect(cmd->address, cmd->type, cmd->background) : ESP_ERR_INVALID_STATE;
    } else if (cmd->op == DISCONNECT) {
        err = pxa_bt_radio_disconnect();
    }
    portENTER_CRITICAL(&lock);
    if (name_saved) {
        memcpy(identity.name, cmd->name, sizeof(identity.name));
        name_loaded = true;
    } else if (cmd->op == VISIBILITY) {
        if (err == ESP_OK) identity.discoverable_transports = cmd->transports;
        if (identity.discoverable_transports) {
            window_start = xTaskGetTickCount();
            window_length = pdMS_TO_TICKS(err == ESP_OK ? cmd->seconds * 1000u : 1000u);
            if (identity.link_state == PXSYS_BT_LINK_CONNECTED && cmd->transports)
                window_length = 0;
        } else window_length = 0;
    } else if (err != ESP_OK && cmd->op == CONNECT) {
        identity.link_state = PXSYS_BT_LINK_IDLE;
    } else if (err != ESP_OK && cmd->op == DISCONNECT &&
               identity.link_state == PXSYS_BT_LINK_DISCONNECTING) {
        identity.link_state = cmd->previous_link;
        if (identity.link_state == PXSYS_BT_LINK_CONNECTING)
            connect_start = xTaskGetTickCount();
        if (scan_waits()) reject_scan(status_of(err));
    }
    /* A controller callback can complete a link before its command returns. */
    if (err != ESP_OK || (cmd->op != CONNECT && cmd->op != DISCONNECT))
        identity.last_error = status_of(err != ESP_OK ? err : resume);
    identity.pending = queued_peer.op != NO_COMMAND;
    if (cmd->op == CONNECT || cmd->op == DISCONNECT) {
        reconnect_start = xTaskGetTickCount();
        reconnect_delay = pdMS_TO_TICKS(15000);
    }
    identity_changed();
    portEXIT_CRITICAL(&lock);
}

void pxa_bt_radio_link_changed(const uint8_t address[6], uint8_t type, bool connected,
                               esp_err_t status)
{
    if (!address) return;
    portENTER_CRITICAL(&lock);
    if (connected || (identity.link_state != PXSYS_BT_LINK_IDLE &&
                      !memcmp(identity.peer, address, sizeof(identity.peer)))) {
        memcpy(identity.peer, address, sizeof(identity.peer));
        identity.peer_type = type;
        bool expired = !connected && status == ESP_OK &&
                       identity.link_state == PXSYS_BT_LINK_DISCONNECTING &&
                       identity.last_error == PXSYS_STATUS_TIMEOUT;
        identity.link_state = connected ? PXSYS_BT_LINK_CONNECTED : PXSYS_BT_LINK_IDLE;
        identity.input_state = PXSYS_BT_INPUT_UNKNOWN;
        if (!connected) {
            reconnect_start = xTaskGetTickCount();
            reconnect_delay = pdMS_TO_TICKS(2000);
        }
        if (!expired) identity.last_error = status_of(status);
        /* The radio ends advertising on a connection. Close Classic visibility
         * too, while keeping the established BLE link. */
        if (connected && identity.discoverable_transports) {
            window_length = 0;
        }
        wake_worker();
        identity_changed();
    }
    portEXIT_CRITICAL(&lock);
}

void pxa_bt_radio_input_changed(pxsys_bt_input_state_t input)
{
    portENTER_CRITICAL(&lock);
    if (identity.link_state == PXSYS_BT_LINK_CONNECTED && identity.input_state != input) {
        identity.input_state = input;
        identity_changed();
    }
    portEXIT_CRITICAL(&lock);
}

void pxa_bt_radio_remember_gamepad(const uint8_t address[6], uint8_t type)
{
    portENTER_CRITICAL(&lock);
    if (target_on && identity.link_state == PXSYS_BT_LINK_CONNECTED &&
        (!preferences.has_peer || preferences.type != type ||
         memcmp(preferences.address, address, sizeof(preferences.address)))) {
        preferences.has_peer = 1;
        preferences.type = type;
        memcpy(preferences.address, address, sizeof(preferences.address));
        preferences_dirty = true;
    }
    portEXIT_CRITICAL(&lock);
    /* The integration poll wakes the worker for NVS writes from radio callbacks. */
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
            /* Leave time to pick a result before looking for the saved peer. */
            reconnect_start = xTaskGetTickCount();
            reconnect_delay = pdMS_TO_TICKS(CHOOSE_DEVICE_MS);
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
                         uint8_t type, int8_t rssi, const uint8_t *name, size_t length,
                         bool connectable)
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
            if (connectable && !d->connectable) {
                d->connectable = 1;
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
        enum { POWER, CANCEL, SCAN, PEER, SAVE_PREFERENCES } op;
        pxa_bt_preferences_t saved;
        peer_command_t peer;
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
        } else if (scan_waits() && identity.link_state == PXSYS_BT_LINK_CONNECTING) {
            op = PEER;
            peer = (peer_command_t){ .op = DISCONNECT, .previous_link = identity.link_state };
            identity.link_state = PXSYS_BT_LINK_DISCONNECTING;
            identity.pending = 1;
            identity_changed();
        } else if (scan_waits()) {
            const TickType_t remaining =
                remaining_ticks(reconnect_start, pdMS_TO_TICKS(AUTOMATIC_LINK_STOP_MS));
            if (!remaining) reject_scan(PXSYS_STATUS_TIMEOUT);
            else waiting_worker = xTaskGetCurrentTaskHandle();
            portEXIT_CRITICAL(&lock);
            if (remaining) (void)ulTaskNotifyTake(pdTRUE, remaining);
            portENTER_CRITICAL(&lock);
            waiting_worker = NULL;
            portEXIT_CRITICAL(&lock);
            continue;
        } else if (scan_pending) {
            op = SCAN;
            scan_pending = false;
            token = radio_token = lease;
            transport = scan_transport;
        } else if (queued_peer.op != NO_COMMAND) {
            op = PEER;
            peer = queued_peer;
            queued_peer.op = NO_COMMAND;
        } else if (preferences_dirty) {
            op = SAVE_PREFERENCES;
            saved = preferences;
            preferences_dirty = false;
        } else if (identity.discoverable_transports || identity.link_state == PXSYS_BT_LINK_CONNECTING) {
            bool visible = identity.discoverable_transports != 0;
            TickType_t remaining = visible ? window_remaining() :
                remaining_ticks(connect_start, pdMS_TO_TICKS(20000));
            if (remaining) {
                /* Keep a sleeping dispatcher only during a requested visibility
                 * window. Notifications and expiry do not require a polling timer. */
                waiting_worker = xTaskGetCurrentTaskHandle();
                portEXIT_CRITICAL(&lock);
                (void)ulTaskNotifyTake(pdTRUE, remaining);
                portENTER_CRITICAL(&lock);
                waiting_worker = NULL;
                portEXIT_CRITICAL(&lock);
                continue;
            }
            op = PEER;
            peer = (peer_command_t){ .op = visible ? VISIBILITY : DISCONNECT,
                                     .previous_link = identity.link_state };
            if (!visible) {
                identity.link_state = PXSYS_BT_LINK_DISCONNECTING;
                identity.last_error = PXSYS_STATUS_TIMEOUT;
            }
            identity.pending = 1;
            identity_changed();
        } else {
            worker_running = false;
            portEXIT_CRITICAL(&lock);
            break;
        }
        portEXIT_CRITICAL(&lock);

        if (op == POWER) {
            esp_err_t err = already_set ? ESP_OK : pxa_bt_radio_power(on);
            bool active = already_set ? on : pxa_bt_radio_is_on();
            esp_err_t name_error = ESP_OK;
            if (active && on && pxa_bt_radio_visibility_capabilities()) {
                name_error = load_name();
                if (name_error == ESP_OK) name_error = pxa_bt_radio_set_name(identity.name);
            }
            portENTER_CRITICAL(&lock);
            atomic_store_explicit(&powered, active, memory_order_relaxed);
            if (!power_pending) {
                target_on = active;
                state.power = active ? PXSYS_BT_ON : PXSYS_BT_OFF;
            }
            if (!active) {
                radio_token = 0;
                identity.discoverable_transports = 0;
                identity.link_state = PXSYS_BT_LINK_IDLE;
                identity.input_state = PXSYS_BT_INPUT_UNKNOWN;
                window_length = 0;
            }
            identity.last_error = status_of(name_error);
            identity_changed();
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
        } else if (op == SCAN) {
            esp_err_t err = pxa_bt_radio_scan(transport, 8, token);
            if (err != ESP_OK) pxa_bt_radio_scan_done(token, err);
        } else if (op == SAVE_PREFERENCES) {
            esp_err_t err = pxa_bt_save_preferences(&saved);
            if (err != ESP_OK) ESP_LOGW("pxa_bt", "Saving Bluetooth preferences failed: %d", (int)err);
        } else run_peer(&peer);
    }
    vTaskDelete(NULL);
}

static pxsys_status_t dispatch(void)
{
    portENTER_CRITICAL(&lock);
    bool launch = !worker_running && (power_pending || cancel_pending || scan_pending || preferences_dirty ||
                                      queued_peer.op != NO_COMMAND);
    if (launch) worker_running = true;
    else wake_worker();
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
    if (queued_peer.op != NO_COMMAND) {
        if (queued_peer.op == CONNECT) identity.link_state = PXSYS_BT_LINK_IDLE;
        if (queued_peer.op == DISCONNECT) identity.link_state = queued_peer.previous_link;
        queued_peer.op = NO_COMMAND;
        identity.pending = 0;
        identity.last_error = PXSYS_STATUS_NO_MEMORY;
        identity_changed();
    }
    state.last_error = PXSYS_STATUS_NO_MEMORY;
    changed();
    portEXIT_CRITICAL(&lock);
    return PXSYS_STATUS_NO_MEMORY;
}

static pxsys_status_t set_power(bool enabled, bool remember)
{
    pxsys_bt_device_t *released = NULL;
    portENTER_CRITICAL(&lock);
    if (remember && preferences.enabled != enabled) {
        preferences.enabled = enabled;
        preferences_dirty = true;
    }
    if (target_on != !!enabled) {
        target_on = enabled;
        reconnect_delay = 0;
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

pxsys_status_t pxa_bluetooth_set_toggle(void *context, pxsys_toggle_control_t control, uint8_t enabled)
{
    (void)context;
    if (control != PXSYS_TOGGLE_BLUETOOTH) return PXSYS_STATUS_UNSUPPORTED;
    if (enabled > 1) return PXSYS_STATUS_INVALID_ARGUMENT;
    return set_power(enabled, true);
}

void pxa_bluetooth_restore(void)
{
    pxa_bt_preferences_t stored = {0};
    if (pxa_bt_load_preferences(&stored) != ESP_OK) return;
    portENTER_CRITICAL(&lock);
    preferences = stored;
    portEXIT_CRITICAL(&lock);
    if (stored.enabled) (void)set_power(true, false);
}

void pxa_bluetooth_suspend(void)
{
    (void)set_power(false, false);
}

void pxa_bluetooth_poll(void)
{
    portENTER_CRITICAL(&lock);
    if (target_on && preferences.has_peer && state.power == PXSYS_BT_ON &&
        !state.scanning && !radio_token && !identity.pending && !identity.discoverable_transports &&
        identity.link_state == PXSYS_BT_LINK_IDLE && !remaining_ticks(reconnect_start, reconnect_delay)) {
        queued_peer = (peer_command_t){ .op = CONNECT, .type = preferences.type, .background = true };
        memcpy(queued_peer.address, preferences.address, sizeof(preferences.address));
        memcpy(identity.peer, preferences.address, sizeof(identity.peer));
        identity.peer_type = preferences.type;
        identity.link_state = PXSYS_BT_LINK_CONNECTING;
        automatic_link = true;
        identity.pending = 1;
        identity.last_error = PXSYS_STATUS_OK;
        connect_start = reconnect_start = xTaskGetTickCount();
        reconnect_delay = pdMS_TO_TICKS(15000);
        identity_changed();
    }
    const bool work = preferences_dirty || queued_peer.op != NO_COMMAND;
    portEXIT_CRITICAL(&lock);
    if (work) (void)dispatch();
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
    const bool automatic = automatic_link && identity.link_state == PXSYS_BT_LINK_CONNECTING;
    if (state.power != PXSYS_BT_ON) result = PXSYS_STATUS_BAD_STATE;
    else if (state.scanning || radio_token || identity.discoverable_transports ||
             (!automatic && (identity.pending || identity.link_state != PXSYS_BT_LINK_IDLE)))
        result = PXSYS_STATUS_BUSY;
    else {
        if (automatic && queued_peer.op == CONNECT) { /* The radio has not seen it. */
            queued_peer.op = NO_COMMAND;
            identity.link_state = PXSYS_BT_LINK_IDLE;
            identity.pending = 0;
            identity_changed();
        }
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
    pxsys_bt_device_t *previous = NULL;
    if (token == lease) {
        previous = release_lease();
        reconnect_delay = pdMS_TO_TICKS(2000);
    }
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

static pxsys_status_t read_identity(void *context, pxsys_bt_identity_t *snapshot)
{
    (void)context;
    if (!snapshot) return PXSYS_STATUS_INVALID_ARGUMENT;
    portENTER_CRITICAL(&lock);
    bool load = !name_loaded && !identity.pending;
    if (load) {
        queued_peer.op = LOAD_NAME;
        identity.pending = 1;
        identity_changed();
    }
    *snapshot = identity;
    snapshot->generation = state.identity_generation;
    if (identity.discoverable_transports) {
        unsigned ticks = window_remaining();
        snapshot->remaining_seconds = (uint16_t)((ticks + pdMS_TO_TICKS(1000) - 1) /
                                                pdMS_TO_TICKS(1000));
    }
    portEXIT_CRITICAL(&lock);
    snapshot->discoverable_capabilities = pxa_bt_radio_visibility_capabilities();
    snapshot->link_capabilities = pxa_bt_radio_link_capabilities();
    return load ? dispatch() : PXSYS_STATUS_OK;
}

static pxsys_status_t request_peer(peer_command_t *command)
{
    pxsys_status_t result = PXSYS_STATUS_OK;
    portENTER_CRITICAL(&lock);
    if (identity.pending) result = PXSYS_STATUS_BUSY;
    else if (command->op == SAVE_NAME) {
        if (state.power == PXSYS_BT_STARTING || state.power == PXSYS_BT_STOPPING)
            result = PXSYS_STATUS_BUSY;
        else if (name_loaded && !strcmp(identity.name, command->name)) command->op = NO_COMMAND;
    } else if (state.power != PXSYS_BT_ON) result = PXSYS_STATUS_BAD_STATE;
    else if (command->op == DISCONNECT) {
        if (identity.link_state != PXSYS_BT_LINK_CONNECTED &&
            identity.link_state != PXSYS_BT_LINK_CONNECTING) result = PXSYS_STATUS_BAD_STATE;
        else {
            command->previous_link = identity.link_state;
            identity.link_state = PXSYS_BT_LINK_DISCONNECTING;
            if (preferences.has_peer) {
                preferences.has_peer = 0;
                preferences_dirty = true;
            }
        }
    } else if (command->op == VISIBILITY && !command->transports) {
        if (!identity.discoverable_transports) command->op = NO_COMMAND;
    } else if (identity.link_state != PXSYS_BT_LINK_IDLE)
        result = PXSYS_STATUS_BUSY;
    else if (command->op == CONNECT) {
        if (identity.discoverable_transports || (state.scanning && scan_transport != PXSYS_BT_LE))
            result = PXSYS_STATUS_BUSY;
        else {
            result = PXSYS_STATUS_NOT_FOUND;
            for (size_t i = 0; i < state.count; ++i) {
                const pxsys_bt_device_t *row = devices + i;
                if (row->transport != PXSYS_BT_LE || row->address_type != command->type ||
                    memcmp(row->address, command->address, sizeof(row->address))) continue;
                if (!row->connectable) result = PXSYS_STATUS_UNSUPPORTED;
                else {
                    memcpy(identity.peer, row->address, sizeof(identity.peer));
                    identity.peer_type = row->address_type;
                    identity.link_state = PXSYS_BT_LINK_CONNECTING;
                    automatic_link = false;
                    connect_start = xTaskGetTickCount();
                    /* Keep this page's results while stopping its current scan. */
                    if (radio_token) cancel_pending = true;
                    result = PXSYS_STATUS_OK;
                }
                break;
            }
        }
    } else if (state.scanning || radio_token) result = PXSYS_STATUS_BUSY;
    if (result == PXSYS_STATUS_OK && command->op != NO_COMMAND) {
        queued_peer = *command;
        identity.pending = 1;
        identity.last_error = PXSYS_STATUS_OK;
        identity_changed();
    }
    portEXIT_CRITICAL(&lock);
    return result == PXSYS_STATUS_OK && command->op != NO_COMMAND ? dispatch() : result;
}

static pxsys_status_t set_name(void *context, const char *name)
{
    (void)context;
    if (!name) return PXSYS_STATUS_INVALID_ARGUMENT;
    size_t size = 0;
    while (size < PXSYS_BT_NAME_MAX && name[size]) ++size;
    if (!pxsys_display_text_validate(pxsys_string(name, size), PXSYS_BT_NAME_MAX - 1) ||
        strspn(name, " ") == size) return PXSYS_STATUS_INVALID_ARGUMENT;
    peer_command_t command = { .op = SAVE_NAME };
    memcpy(command.name, name, size);
    return request_peer(&command);
}

static pxsys_status_t set_discoverable(void *context, uint8_t transports, uint16_t seconds)
{
    (void)context;
    if (transports & ~pxa_bt_radio_visibility_capabilities()) return PXSYS_STATUS_UNSUPPORTED;
    if ((transports == 0) != (seconds == 0) || seconds > PXSYS_BT_DISCOVERABLE_SECONDS)
        return PXSYS_STATUS_INVALID_ARGUMENT;
    peer_command_t command = { .op = VISIBILITY, .transports = transports, .seconds = seconds };
    return request_peer(&command);
}

static pxsys_status_t connect_device(void *context, const uint8_t address[6], uint8_t type)
{
    (void)context;
    if (!address) return PXSYS_STATUS_INVALID_ARGUMENT;
    if (!(pxa_bt_radio_link_capabilities() & PXSYS_BT_LE)) return PXSYS_STATUS_UNSUPPORTED;
    peer_command_t command = { .op = CONNECT, .type = type };
    memcpy(command.address, address, sizeof(command.address));
    return request_peer(&command);
}

static pxsys_status_t disconnect_device(void *context)
{
    (void)context;
    peer_command_t command = { .op = DISCONNECT };
    return request_peer(&command);
}

const pxsys_bt_provider_t *pxa_bluetooth_provider(void)
{
    static const pxsys_bt_provider_t provider = {
        .read = read_snapshot, .scan_start = scan_start, .scan_stop = scan_stop,
        .read_session = read_session, .read_identity = read_identity,
        .set_name = set_name, .set_discoverable = set_discoverable,
        .connect = connect_device, .disconnect = disconnect_device
    };
    return &provider;
}

void pxa_bluetooth_update_status(pxsys_system_status_snapshot_t *snapshot)
{
    snapshot->bluetooth_supported = 1;
    snapshot->bluetooth_enabled = atomic_load_explicit(&powered, memory_order_relaxed);
}

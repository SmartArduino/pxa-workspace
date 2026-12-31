#include "radio.h"
#include "identity_io.h"
#include "pxa_bluetooth.h"
#include "pxa_test_platform.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static bool powered, locked, fail_dispatch;
static void (*pending)(void *);
static uint32_t active;
static unsigned cancels, starts;
void test_enter(void) { assert(!locked); locked = true; }
void test_leave(void) { assert(locked); locked = false; }
void vTaskDelete(TaskHandle_t task) { assert(!task && !locked); }
int xTaskCreate(void (*fn)(void *), const char *name, unsigned stack, void *arg,
                unsigned priority, TaskHandle_t *out)
{
    (void)name; (void)stack; (void)priority;
    assert(!out && !pending && !locked && !arg);
    if (fail_dispatch) return 0;
    pending = fn;
    return pdPASS;
}
static char stored_name[PXSYS_BT_NAME_MAX], live_name[PXSYS_BT_NAME_MAX];
static unsigned writes, reads, windows;
static pxa_bt_preferences_t saved_preferences;
esp_err_t pxa_bt_load_preferences(pxa_bt_preferences_t *preferences)
{
    *preferences = saved_preferences;
    return ESP_OK;
}
esp_err_t pxa_bt_save_preferences(const pxa_bt_preferences_t *preferences)
{
    saved_preferences = *preferences;
    return ESP_OK;
}
void test_log(const char *tag, const char *format, ...) { (void)tag; (void)format; }

static bool fail_store;
static bool rename_while_visible;
static bool defer_connection;
static TickType_t now;
static void (*during_wait)(void);
static uint8_t linked_peer[6];
static uint8_t linked_type;
TickType_t xTaskGetTickCount(void) { return now; }
TaskHandle_t xTaskGetCurrentTaskHandle(void) { return (void *)&now; }
void xTaskNotifyGive(TaskHandle_t task) { assert(task == (void *)&now); }
uint32_t ulTaskNotifyTake(int clear, TickType_t ticks)
{
    assert(!locked && clear && ticks);
    if (rename_while_visible) {
        rename_while_visible = false;
        now += pdMS_TO_TICKS(500);
        assert(pxa_bluetooth_provider()->set_name(NULL, "游戏机") == PXSYS_STATUS_OK);
        return 1;
    }
    if (during_wait) {
        void (*step)(void) = during_wait;
        during_wait = NULL;
        now += pdMS_TO_TICKS(1000);
        step();
        return 1;
    }
    now += ticks;
    return 0;
}
uint8_t pxa_bt_radio_visibility_capabilities(void) { return 3; }
uint8_t pxa_bt_radio_link_capabilities(void) { return PXSYS_BT_LE; }
esp_err_t pxa_bt_load_name(char name[PXSYS_BT_NAME_MAX])
{
    ++reads;
    if (stored_name[0]) strcpy(name, stored_name);
    return ESP_OK;
}
esp_err_t pxa_bt_save_name(const char *name)
{
    ++writes;
    if (fail_store) return ESP_FAIL;
    strcpy(stored_name, name);
    return ESP_OK;
}
esp_err_t pxa_bt_radio_set_name(const char *name)
{
    assert(powered && !locked);
    strcpy(live_name, name);
    return ESP_OK;
}
esp_err_t pxa_bt_radio_set_visible(uint8_t mask)
{
    assert(powered && !locked);
    if (mask) ++windows;
    return ESP_OK;
}
static bool last_background;
esp_err_t pxa_bt_radio_connect(const uint8_t address[6], uint8_t type, bool background)
{
    last_background = background;
    memcpy(linked_peer, address, 6);
    linked_type = type;
    if (!defer_connection) pxa_bt_radio_link_changed(address, type, true, ESP_OK);
    return ESP_OK;
}
static bool fail_disconnect, silent_disconnect;
static unsigned disconnects;
esp_err_t pxa_bt_radio_disconnect(void)
{
    ++disconnects;
    if (fail_disconnect) {
        fail_disconnect = false;
        return ESP_FAIL;
    }
    if (silent_disconnect) return ESP_OK;
    pxa_bt_radio_link_changed(linked_peer, linked_type, false, ESP_OK);
    return ESP_OK;
}
static uint32_t reconnection_scan;
static void scan_during_reconnection(void)
{
    assert(pxa_bluetooth_provider()->scan_start(NULL, PXSYS_BT_LE, &reconnection_scan) == PXSYS_STATUS_OK);
    assert(reconnection_scan && !active);
}
static void run_worker(void)
{
    void (*fn)(void *) = pending;
    assert(fn);
    pending = NULL;
    fn(NULL);
}
uint8_t pxa_bt_radio_capabilities(void) { return PXA_BT_RADIO_BLE | PXA_BT_RADIO_CLASSIC; }
bool pxa_bt_radio_is_on(void) { return powered; }
esp_err_t pxa_bt_radio_power(bool enable)
{
    assert(!locked);
    if (!enable && active) pxa_bt_radio_cancel();
    powered = enable;
    return ESP_OK;
}
esp_err_t pxa_bt_radio_scan(uint8_t transport, uint8_t seconds, uint32_t token)
{
    assert(powered && !locked && seconds && !active);
    ++starts;
    active = token;
    uint8_t a[6] = {9};
    pxa_bt_radio_result(token, transport, a, 0, -41, (const uint8_t *)"PXA", 3, true);
    return ESP_OK;
}
esp_err_t pxa_bt_radio_cancel(void)
{
    assert(active && !locked);
    ++cancels;
    pxa_bt_radio_scan_done(active, ESP_OK);
    active = 0;
    return ESP_OK;
}

int main(void)
{
    const pxsys_bt_provider_t *bt = pxa_bluetooth_provider();
    pxsys_bt_snapshot_t snap = {0};
    pxsys_bt_device_t rows[PXSYS_BT_DEVICE_MAX];
    const uint8_t a[6] = {9};
    uint32_t token = 0, rejected = 0;
    bt->read(NULL, 0, &snap, NULL, 0);
    assert(snap.power == PXSYS_BT_OFF && snap.generation && !pending);
    assert(bt->scan_start(NULL, PXSYS_BT_LE, &token) == PXSYS_STATUS_BAD_STATE);
    pxsys_bt_identity_t identity;
    assert(reads == 0 && !pending);
    assert(bt->read_identity(NULL, &identity) == PXSYS_STATUS_OK);
    run_worker();
    assert(reads == 1 && writes == 0);
    assert(bt->set_name(NULL, "") == PXSYS_STATUS_INVALID_ARGUMENT);
    assert(bt->set_name(NULL, "    ") == PXSYS_STATUS_INVALID_ARGUMENT);
    assert(bt->set_name(NULL, "PXA GameKit") == PXSYS_STATUS_OK);
    run_worker();
    assert(writes == 1 && !strcmp(stored_name, "PXA GameKit"));
    assert(bt->set_name(NULL, "PXA GameKit") == PXSYS_STATUS_OK && !pending);
    fail_dispatch = true;
    assert(pxa_bluetooth_set_toggle(NULL, PXSYS_TOGGLE_BLUETOOTH, 1) == PXSYS_STATUS_NO_MEMORY);
    fail_dispatch = false;
    assert(pxa_bluetooth_set_toggle(NULL, PXSYS_TOGGLE_BLUETOOTH, 1) == PXSYS_STATUS_OK);
    assert(pxa_bluetooth_set_toggle(NULL, PXSYS_TOGGLE_BLUETOOTH, 0) == PXSYS_STATUS_OK);
    run_worker();
    assert(!powered);
    assert(pxa_bluetooth_set_toggle(NULL, PXSYS_TOGGLE_BLUETOOTH, 1) == PXSYS_STATUS_OK);
    run_worker();
    assert(!strcmp(live_name, stored_name));
    fail_store = true;
    assert(bt->set_name(NULL, "bad write") == PXSYS_STATUS_OK);
    run_worker();
    assert(!strcmp(live_name, stored_name));
    fail_store = false;
    assert(bt->set_discoverable(NULL, 3, 121) == PXSYS_STATUS_INVALID_ARGUMENT);
    rename_while_visible = true;
    assert(bt->set_discoverable(NULL, 3, 3) == PXSYS_STATUS_OK);
    run_worker();
    assert(windows == 2 && now == pdMS_TO_TICKS(3000));
    assert(!strcmp(stored_name, "游戏机") && !strcmp(live_name, stored_name));
    assert(bt->read_identity(NULL, &identity) == PXSYS_STATUS_OK);
    assert(!identity.pending && !identity.discoverable_transports);
    fail_dispatch = true;
    assert(bt->scan_start(NULL, PXSYS_BT_LE, &token) == PXSYS_STATUS_NO_MEMORY && !token);
    fail_dispatch = false;
    assert(bt->scan_start(NULL, PXSYS_BT_LE, &token) == PXSYS_STATUS_OK && token);
    bt->scan_stop(NULL, token);
    run_worker();
    assert(starts == 0 && cancels == 0);
    assert(bt->scan_start(NULL, PXSYS_BT_LE, &token) == PXSYS_STATUS_OK && token);
    run_worker();
    assert(bt->scan_start(NULL, PXSYS_BT_CLASSIC, &rejected) == PXSYS_STATUS_BUSY && !rejected);
    bt->read(NULL, 0, &snap, rows, 1);
    assert(snap.session == token && snap.count == 1 && !strcmp(rows[0].name, "PXA"));
    uint32_t before = snap.generation;
    pxa_bt_radio_result(token, PXSYS_BT_LE, a, 0, -42, NULL, 0, false);
    pxa_bt_radio_result(token, PXSYS_BT_LE, a, 0, INT8_MAX, NULL, 0, false);
    rows[0].address_type = 99;
    bt->read(NULL, before, &snap, rows, 1);
    assert(snap.generation == before && rows[0].address_type == 99);
    const uint8_t weak[6] = {8};
    pxa_bt_radio_result(token, PXSYS_BT_LE, weak, 1, INT8_MAX, NULL, 0, false);
    bt->read(NULL, 0, &snap, rows, 2);
    assert(rows[0].rssi == -41 && rows[1].rssi == INT8_MIN);
    pxa_bt_radio_result(token, PXSYS_BT_LE, weak, 1, -127, NULL, 0, false);
    bt->read(NULL, 0, &snap, rows, 2);
    assert(rows[1].rssi == -127);
    for (unsigned i = 0; i < 32; ++i) {
        uint8_t next[6] = {0, (uint8_t)i};
        pxa_bt_radio_result(token, PXSYS_BT_LE, next, 1, -60, NULL, 0, false);
    }
    uint8_t named[6] = {7, 7};
    pxa_bt_radio_result(token, PXSYS_BT_LE, named, 1, -48, (const uint8_t *)"Test peer", 9, false);
    pxa_bt_radio_scan_done(active, ESP_OK);
    active = 0;
    assert(bt->read_session(NULL, token, 0, &snap, 1, rows, 1) == PXSYS_STATUS_OK);
    assert(!snap.scanning && snap.count == PXSYS_BT_DEVICE_MAX && rows[0].address_type == 1 &&
           !strcmp(rows[0].name, "Test peer"));
    uint32_t next = 0;
    assert(bt->scan_start(NULL, PXSYS_BT_CLASSIC, &next) == PXSYS_STATUS_OK && next != token);
    run_worker();
    bt->scan_stop(NULL, token);
    pxa_bt_radio_scan_done(token, ESP_FAIL);
    assert(bt->read_session(NULL, token, 0, &snap, 0, rows, 1) == PXSYS_STATUS_NOT_FOUND);
    assert(bt->read_session(NULL, next, 0, &snap, 0, rows, 1) == PXSYS_STATUS_OK && snap.scanning);
    assert(pxa_bluetooth_set_toggle(NULL, PXSYS_TOGGLE_BLUETOOTH, 0) == PXSYS_STATUS_OK);
    run_worker();
    bt->read(NULL, 0, &snap, rows, 1);
    assert(!pending && !snap.count && !snap.session && snap.power == PXSYS_BT_OFF && cancels == 1);
    assert(bt->read_session(NULL, next, 0, &snap, 0, rows, 1) == PXSYS_STATUS_NOT_FOUND);
    assert(bt->connect(NULL, a, 0) == PXSYS_STATUS_BAD_STATE);
    assert(pxa_bluetooth_set_toggle(NULL, PXSYS_TOGGLE_BLUETOOTH, 1) == PXSYS_STATUS_OK);
    run_worker();
    assert(bt->scan_start(NULL, PXSYS_BT_LE, &token) == PXSYS_STATUS_OK);
    run_worker();
    assert(bt->connect(NULL, weak, 1) == PXSYS_STATUS_NOT_FOUND);
    assert(bt->connect(NULL, a, 0) == PXSYS_STATUS_OK);
    run_worker();
    assert(!active && cancels == 2);
    assert(bt->read_session(NULL, token, 0, &snap, 0, rows, 1) == PXSYS_STATUS_OK &&
           !snap.scanning && snap.count == 1);
    assert(bt->read_identity(NULL, &identity) == PXSYS_STATUS_OK);
    assert(!last_background);
    assert(identity.link_state == PXSYS_BT_LINK_CONNECTED && !memcmp(identity.peer, a, 6));
    pxa_bt_radio_input_changed(PXSYS_BT_INPUT_READY);
    pxa_bt_radio_remember_gamepad(a, 0);
    pxa_bluetooth_poll();
    run_worker();
    assert(saved_preferences.enabled && saved_preferences.has_peer);
    pxa_bluetooth_suspend();
    run_worker();
    assert(!powered && saved_preferences.enabled && saved_preferences.has_peer);
    pxa_bluetooth_restore();
    run_worker();
    pxa_bluetooth_poll();
    run_worker();
    assert(last_background);
    assert(bt->read_identity(NULL, &identity) == PXSYS_STATUS_OK &&
           identity.link_state == PXSYS_BT_LINK_CONNECTED);
    assert(bt->disconnect(NULL) == PXSYS_STATUS_OK);
    run_worker();
    assert(!saved_preferences.has_peer);
    assert(bt->read_identity(NULL, &identity) == PXSYS_STATUS_OK && identity.link_state == PXSYS_BT_LINK_IDLE);
    assert(bt->scan_start(NULL, PXSYS_BT_LE, &token) == PXSYS_STATUS_OK);
    run_worker();
    pxa_bt_radio_scan_done(active, ESP_OK);
    active = 0;
    defer_connection = true;
    TickType_t before_connect = now;
    assert(bt->connect(NULL, a, 0) == PXSYS_STATUS_OK);
    run_worker();
    assert(now - before_connect == pdMS_TO_TICKS(20000));
    assert(bt->read_identity(NULL, &identity) == PXSYS_STATUS_OK);
    assert(identity.link_state == PXSYS_BT_LINK_IDLE && identity.last_error == PXSYS_STATUS_TIMEOUT);
    bt->scan_stop(NULL, token);

    /* The saved gamepad is switched off. Looking for another device must not
     * have to wait for the attempts to reach it. */
    memcpy(saved_preferences.address, a, 6);
    saved_preferences.has_peer = saved_preferences.enabled = 1;
    pxa_bluetooth_suspend();
    run_worker();
    pxa_bluetooth_restore();
    run_worker();
    pxa_bluetooth_poll();
    during_wait = scan_during_reconnection;
    run_worker();
    assert(!during_wait && last_background && active && active == reconnection_scan);
    assert(saved_preferences.has_peer);
    assert(bt->connect(NULL, weak, 1) == PXSYS_STATUS_NOT_FOUND);
    pxa_bt_radio_scan_done(active, ESP_OK);
    active = 0;
    now += pdMS_TO_TICKS(29000);
    pxa_bluetooth_poll();
    assert(!pending); /* Time to pick a result. */
    bt->scan_stop(NULL, reconnection_scan);
    now += pdMS_TO_TICKS(2000);
    /* Before the worker runs, the attempt is only a queue entry. */
    pxa_bluetooth_poll();
    unsigned drops = disconnects;
    assert(pending && bt->scan_start(NULL, PXSYS_BT_LE, &token) == PXSYS_STATUS_OK);
    run_worker();
    assert(active == token && disconnects == drops);
    pxa_bt_radio_scan_done(active, ESP_OK);
    active = 0;
    bt->scan_stop(NULL, token);
    /* A radio that cannot stop the attempt rejects the scan. */
    now += pdMS_TO_TICKS(2000);
    pxa_bluetooth_poll();
    fail_disconnect = true;
    during_wait = scan_during_reconnection;
    run_worker();
    assert(!active && !fail_disconnect);
    bt->read(NULL, 0, &snap, rows, 1);
    assert(!snap.scanning && !snap.session && snap.last_error == PXSYS_STATUS_UNAVAILABLE);
    bt->scan_stop(NULL, reconnection_scan);
    /* No answer at all ends the wait too. */
    now += pdMS_TO_TICKS(16000);
    pxa_bluetooth_poll();
    silent_disconnect = true;
    during_wait = scan_during_reconnection;
    run_worker();
    silent_disconnect = false;
    bt->read(NULL, 0, &snap, rows, 1);
    assert(!active && !snap.scanning && snap.last_error == PXSYS_STATUS_TIMEOUT);
    bt->scan_stop(NULL, reconnection_scan);
    puts("Cold start, allocation failure, early cancel, bounded results, duplicate suppression, scoped paging, stale callbacks and power-off passed.");
    puts("Stored names, live rename rollback, visibility expiry, BLE connect, disconnect and timeout passed.");
}

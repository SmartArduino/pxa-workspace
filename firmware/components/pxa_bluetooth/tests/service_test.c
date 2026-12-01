#include "radio.h"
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
    pxa_bt_radio_result(token, transport, a, 0, -41, (const uint8_t *)"PXA", 3);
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
    fail_dispatch = true;
    assert(pxa_bluetooth_set_toggle(NULL, PXSYS_TOGGLE_BLUETOOTH, 1) == PXSYS_STATUS_NO_MEMORY);
    fail_dispatch = false;
    assert(pxa_bluetooth_set_toggle(NULL, PXSYS_TOGGLE_BLUETOOTH, 1) == PXSYS_STATUS_OK);
    assert(pxa_bluetooth_set_toggle(NULL, PXSYS_TOGGLE_BLUETOOTH, 0) == PXSYS_STATUS_OK);
    run_worker();
    assert(!powered);
    assert(pxa_bluetooth_set_toggle(NULL, PXSYS_TOGGLE_BLUETOOTH, 1) == PXSYS_STATUS_OK);
    run_worker();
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
    pxa_bt_radio_result(token, PXSYS_BT_LE, a, 0, -42, NULL, 0);
    pxa_bt_radio_result(token, PXSYS_BT_LE, a, 0, INT8_MAX, NULL, 0);
    rows[0].address_type = 99;
    bt->read(NULL, before, &snap, rows, 1);
    assert(snap.generation == before && rows[0].address_type == 99);
    const uint8_t weak[6] = {8};
    pxa_bt_radio_result(token, PXSYS_BT_LE, weak, 1, INT8_MAX, NULL, 0);
    bt->read(NULL, 0, &snap, rows, 2);
    assert(rows[0].rssi == -41 && rows[1].rssi == INT8_MIN);
    pxa_bt_radio_result(token, PXSYS_BT_LE, weak, 1, -127, NULL, 0);
    bt->read(NULL, 0, &snap, rows, 2);
    assert(rows[1].rssi == -127);
    for (unsigned i = 0; i < 32; ++i) {
        uint8_t next[6] = {0, (uint8_t)i};
        pxa_bt_radio_result(token, PXSYS_BT_LE, next, 1, -60, NULL, 0);
    }
    uint8_t named[6] = {7, 7};
    pxa_bt_radio_result(token, PXSYS_BT_LE, named, 1, -48, (const uint8_t *)"Test peer", 9);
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
    puts("Cold start, allocation failure, early cancel, bounded results, duplicate suppression, scoped paging, stale callbacks and power-off passed.");
}

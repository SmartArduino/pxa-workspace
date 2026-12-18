// SPDX-License-Identifier: Apache-2.0
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include "pxa_bluetooth.h"

#if !PXA_BLUETOOTH_AVAILABLE
#error "Build with the matching PXA discovery stack defaults"
#endif

static const pxsys_bt_provider_t* bt;
static unsigned cycle;

static pxsys_bt_snapshot_t snapshot(void) {
    pxsys_bt_snapshot_t state;
    bt->read(bt->context, 0, &state, NULL, 0);
    return state;
}

static void sample(const char* phase, uint8_t transport, int64_t start, pxsys_status_t rc) {
    pxsys_bt_snapshot_t state = snapshot();
    uint32_t dram = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
    uint32_t psram = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
    printf("BT_TEST phase=%s cycle=%u transport=%u rc=%d error=%d power=%u scanning=%u count=%u"
           " elapsed_ms=%lld dram_free=%zu dram_largest=%zu psram_total=%zu psram_free=%zu"
           " psram_largest=%zu tasks=%u\n", phase, cycle, transport, (int)rc,
           (int)state.last_error, state.power, state.scanning, state.count,
           (long long)((esp_timer_get_time() - start) / 1000),
           heap_caps_get_free_size(dram), heap_caps_get_largest_free_block(dram),
           heap_caps_get_total_size(psram), heap_caps_get_free_size(psram),
           heap_caps_get_largest_free_block(psram), (unsigned)uxTaskGetNumberOfTasks());
}

static bool set_power(bool on) {
    const int64_t start = esp_timer_get_time();
    pxsys_status_t rc = pxa_bluetooth_set_toggle(NULL, PXSYS_TOGGLE_BLUETOOTH, on);
    const uint8_t target = on ? PXSYS_BT_ON : PXSYS_BT_OFF;
    while (rc == PXSYS_STATUS_OK) {
        pxsys_bt_snapshot_t state = snapshot();
        if (state.power == target) {
            rc = state.last_error;
            break;
        }
        if (state.power != PXSYS_BT_STARTING && state.power != PXSYS_BT_STOPPING) {
            rc = state.last_error ? state.last_error : PXSYS_STATUS_BAD_STATE;
            break;
        }
        if (esp_timer_get_time() - start >= 15000000) {
            rc = PXSYS_STATUS_TIMEOUT;
            break;
        }
        vTaskDelay(1);
    }
    sample(on ? "power_on" : "power_off", 0, start, rc);
    return rc == PXSYS_STATUS_OK;
}

static pxsys_status_t verify_results(uint32_t token, uint8_t transport) {
    pxsys_bt_snapshot_t state;
    pxsys_bt_device_t devices[PXSYS_BT_DEVICE_MAX];
    pxsys_status_t rc = bt->read_session(bt->context, token, 0, &state, 0,
                                         devices, PXSYS_BT_DEVICE_MAX);
    if (rc != PXSYS_STATUS_OK) return rc;
    if (state.last_error != PXSYS_STATUS_OK) return state.last_error;
    if (state.scanning || state.count > PXSYS_BT_DEVICE_MAX) return PXSYS_STATUS_BAD_STATE;
    for (unsigned i = 0; i < state.count; ++i) {
        if (devices[i].transport != transport || !memchr(devices[i].name, 0, sizeof(devices[i].name)))
            return PXSYS_STATUS_BAD_STATE;
    }
    return PXSYS_STATUS_OK;
}

static bool scan(uint8_t transport, bool cancel) {
    const int64_t start = esp_timer_get_time();
    uint32_t token = 0;
    pxsys_status_t rc;
    do {
        rc = bt->scan_start(bt->context, transport, &token);
        if (rc != PXSYS_STATUS_BUSY) break;
        /* The host may still be finishing the preceding cancellation. */
        vTaskDelay(1);
    } while (esp_timer_get_time() - start < 5000000);
    if (rc == PXSYS_STATUS_OK && !token) rc = PXSYS_STATUS_BAD_STATE;
    if (rc == PXSYS_STATUS_OK && cancel) {
        vTaskDelay(pdMS_TO_TICKS(400));
        pxsys_bt_snapshot_t state = snapshot();
        if (!state.scanning || state.session != token) rc = PXSYS_STATUS_BAD_STATE;
    } else if (rc == PXSYS_STATUS_OK) {
        while (snapshot().scanning && esp_timer_get_time() - start < 45000000)
            vTaskDelay(pdMS_TO_TICKS(30));
        rc = snapshot().scanning ? PXSYS_STATUS_TIMEOUT : verify_results(token, transport);
    }
    sample(cancel ? "before_cancel" : "scan_done", transport, start, rc);
    if (token) {
        bt->scan_stop(bt->context, token);
        pxsys_bt_snapshot_t state;
        if (bt->read_session(bt->context, token, 0, &state, 0, NULL, 0) != PXSYS_STATUS_NOT_FOUND ||
            snapshot().scanning)
            rc = PXSYS_STATUS_BAD_STATE;
    }
    sample(cancel ? "cancelled" : "released", transport, start, rc);
    return rc == PXSYS_STATUS_OK;
}

void app_main(void) {
    esp_err_t err = nvs_flash_init();
    if (err != ESP_OK) {
        printf("BT_TEST_RESULT FAIL target=%s completed_cycles=0 phase=nvs_init esp_err=%d\n",
               CONFIG_IDF_TARGET, (int)err);
        return;
    }
    bt = pxa_bluetooth_provider();
    vTaskDelay(pdMS_TO_TICKS(250));
    const pxsys_bt_snapshot_t cold = snapshot();
#if CONFIG_IDF_TARGET_ESP32S31
    const uint8_t expected = PXSYS_BT_LE | PXSYS_BT_CLASSIC;
#else
    const uint8_t expected = PXSYS_BT_LE;
#endif
    sample("cold", 0, esp_timer_get_time(), PXSYS_STATUS_OK);
    bool ok = cold.power == PXSYS_BT_OFF && cold.capabilities == expected;
    unsigned completed = 0;
    for (cycle = 1; ok && cycle <= 3; ++cycle) {
        ok = set_power(true);
        if (ok) ok = scan(PXSYS_BT_LE, cycle == 2);
        if (ok && (expected & PXSYS_BT_CLASSIC)) ok = scan(PXSYS_BT_CLASSIC, cycle == 2);
        if (!set_power(false)) ok = false;
        vTaskDelay(pdMS_TO_TICKS(250));
        sample("off_idle", 0, esp_timer_get_time(), ok ? PXSYS_STATUS_OK : PXSYS_STATUS_BAD_STATE);
        if (ok) ++completed;
    }
    printf("BT_TEST_RESULT %s target=%s completed_cycles=%u capabilities=%u\n",
           ok && completed == 3 ? "PASS" : "FAIL", CONFIG_IDF_TARGET, completed, cold.capabilities);
}

#include "radio.h"
#include "sdkconfig.h"

#include <stdatomic.h>
#if CONFIG_BT_CONTROLLER_ENABLED
#include "esp_bt.h"
#else
#include "radio_p4_hci.h"
#endif
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "host/ble_gap.h"
#include "host/ble_hs.h"
#include "host/util/util.h"
#include "nimble/nimble_port.h"

enum { SYNC_OK = 1, SYNC_ERROR = 2 };
static EventGroupHandle_t events;
static _Atomic(TaskHandle_t) stopping_task;
static atomic_uint scan_token;
static bool port_initialized;
static bool host_running;

uint8_t pxa_bt_radio_capabilities(void)
{
    return PXA_BT_RADIO_BLE;
}

bool pxa_bt_radio_is_on(void)
{
#if CONFIG_BT_CONTROLLER_ENABLED
    return events && esp_bt_controller_get_status() == ESP_BT_CONTROLLER_STATUS_ENABLED;
#else
    return host_running;
#endif
}

static void finish_scan(uint32_t token, esp_err_t status)
{
    if (token && atomic_compare_exchange_strong(&scan_token, &token, 0)) {
        pxa_bt_radio_scan_done(token, status);
    }
}

static void host_reset(int reason)
{
    (void)reason;
    xEventGroupClearBits(events, SYNC_OK);
    finish_scan(atomic_load(&scan_token), ESP_FAIL);
}

static void host_sync(void)
{
    int rc = ble_hs_util_ensure_addr(0);
    xEventGroupSetBits(events, rc == 0 ? SYNC_OK : SYNC_ERROR);
}

static void host_task(void *arg)
{
    (void)arg;
    nimble_port_run();
    /* After signaling, never touch this generation of host resources again. */
    TaskHandle_t waiter = atomic_load(&stopping_task);
    if (waiter) xTaskNotifyGive(waiter);
    vTaskDelete(NULL);
}

static int discovery(struct ble_gap_event *event, void *arg)
{
    uint32_t token = (uintptr_t)arg;
    if (event->type == BLE_GAP_EVENT_DISC_COMPLETE) {
        finish_scan(token, event->disc_complete.reason == 0 ? ESP_OK : ESP_FAIL);
    } else {
#if MYNEWT_VAL(BLE_EXT_ADV)
        if (event->type != BLE_GAP_EVENT_EXT_DISC) return 0;
        const struct ble_gap_ext_disc_desc *dev = &event->ext_disc;
        bool connectable = (dev->props & (BLE_HCI_ADV_CONN_MASK | BLE_HCI_ADV_SCAN_RSP_MASK)) == BLE_HCI_ADV_CONN_MASK;
#else
        if (event->type != BLE_GAP_EVENT_DISC) return 0;
        const struct ble_gap_disc_desc *dev = &event->disc;
        bool connectable = dev->event_type == BLE_HCI_ADV_RPT_EVTYPE_ADV_IND ||
                           dev->event_type == BLE_HCI_ADV_RPT_EVTYPE_DIR_IND;
#endif
        if (atomic_load(&scan_token) != token) return 0;
        size_t name_len;
        const uint8_t *name = pxa_bt_radio_name(dev->data, dev->length_data, &name_len);
        uint8_t address[6];
        for (size_t i = 0; i < sizeof(address); ++i) {
            address[i] = dev->addr.val[sizeof(address) - 1 - i];
        }
        pxa_bt_radio_result(token, PXA_BT_RADIO_BLE, address, dev->addr.type, dev->rssi,
                            name, name_len, connectable);
    }
    return 0;
}

esp_err_t pxa_bt_radio_cancel(void)
{
    uint32_t token = atomic_load(&scan_token);
    if (!token) return ESP_OK;
    int rc = ble_gap_disc_cancel();
    if (rc != 0 && rc != BLE_HS_EALREADY) return ESP_FAIL;
    /* NimBLE doesn't send DISC_COMPLETE for a successful local cancel. */
    finish_scan(token, ESP_OK);
    return ESP_OK;
}

static esp_err_t power_off(void)
{
    esp_err_t err;
    if (host_running) {
        err = pxa_bt_radio_cancel();
        if (err != ESP_OK) return err;
        /* Command tasks reserve their direct notification for this join. */
        atomic_store(&stopping_task, xTaskGetCurrentTaskHandle());
        if (nimble_port_stop() != 0) {
            atomic_store(&stopping_task, NULL);
            return ESP_FAIL;
        }
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        atomic_store(&stopping_task, NULL);
        host_running = false;
    }
    if (port_initialized) {
#if CONFIG_BT_CONTROLLER_ENABLED
        /* A previous partial deinit may already have stopped the host and
         * disabled the controller. Resume from the SDK's actual stage. */
        switch (esp_bt_controller_get_status()) {
        case ESP_BT_CONTROLLER_STATUS_ENABLED:
            err = nimble_port_deinit();
            break;
        case ESP_BT_CONTROLLER_STATUS_INITED:
            err = esp_bt_controller_deinit();
            break;
        default:
            err = ESP_OK;
            break;
        }
#else
        err = nimble_port_deinit();
#endif
        if (err != ESP_OK) return err;
        port_initialized = false;
    }
    if (events) {
        vEventGroupDelete(events);
        events = NULL;
    }
    return ESP_OK;
}

esp_err_t pxa_bt_radio_power(bool enabled)
{
    if (!enabled) return power_off();
    if (host_running) return ESP_OK;
    if (events) {
        esp_err_t err = power_off();
        if (err != ESP_OK) return err;
    }
#if CONFIG_BT_CONTROLLER_ENABLED
    if (esp_bt_controller_get_status() != ESP_BT_CONTROLLER_STATUS_IDLE) return ESP_ERR_INVALID_STATE;
#endif
    events = xEventGroupCreate();
    if (!events) return ESP_ERR_NO_MEM;

    esp_err_t err = nimble_port_init();
    port_initialized = err == ESP_OK;
#if !CONFIG_BT_CONTROLLER_ENABLED
    if (err == ESP_OK) err = pxa_bt_p4_hci_status();
#endif
    if (err == ESP_OK) {
        ble_hs_cfg.sync_cb = host_sync;
        ble_hs_cfg.reset_cb = host_reset;
        /* One stack task, with the same affinity, stack and priority as the IDF port.
         * Own its exit handshake so stop/start can't race destruction of the old task. */
        host_running = xTaskCreatePinnedToCore(host_task, "nimble_host", NIMBLE_HS_STACK_SIZE,
                                               NULL, configMAX_PRIORITIES - 4, NULL,
                                               NIMBLE_CORE) == pdPASS;
        if (!host_running) {
            err = ESP_ERR_NO_MEM;
        } else {
            EventBits_t bits = xEventGroupWaitBits(events, SYNC_OK | SYNC_ERROR, pdFALSE,
                                                  pdFALSE, pdMS_TO_TICKS(5000));
            if (bits & SYNC_OK) return ESP_OK;
            err = bits & SYNC_ERROR ? ESP_FAIL : ESP_ERR_TIMEOUT;
        }
    }
    esp_err_t cleanup = power_off();
    return cleanup == ESP_OK ? err : cleanup;
}

esp_err_t pxa_bt_radio_scan(uint8_t transport, uint8_t seconds, uint32_t token)
{
    if (transport != PXA_BT_RADIO_BLE) return ESP_ERR_NOT_SUPPORTED;
    if (!seconds || !token) return ESP_ERR_INVALID_ARG;
    if (!host_running || !ble_hs_synced() || atomic_load(&scan_token)) return ESP_ERR_INVALID_STATE;

    uint8_t address_type;
    if (ble_hs_id_infer_auto(0, &address_type) != 0) return ESP_ERR_INVALID_STATE;
    const struct ble_gap_disc_params params = {
        .itvl = 0x80, .window = 0x20, .filter_duplicates = 1,
    };
    atomic_store(&scan_token, token);
    int rc = ble_gap_disc(address_type, seconds * 1000, &params, discovery, (void *)(uintptr_t)token);
    if (rc == 0) return ESP_OK;
    atomic_store(&scan_token, 0);
    return rc == BLE_HS_ENOMEM ? ESP_ERR_NO_MEM : ESP_FAIL;
}

/* Observer builds scan for peers. The service owns the stored local name. */
uint8_t pxa_bt_radio_visibility_capabilities(void) { return 0; }
uint8_t pxa_bt_radio_link_capabilities(void) { return 0; }

esp_err_t pxa_bt_radio_set_name(const char *name)
{
    (void)name;
    return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t pxa_bt_radio_set_visible(uint8_t transports)
{
    return transports ? ESP_ERR_NOT_SUPPORTED : ESP_OK;
}

esp_err_t pxa_bt_radio_connect(const uint8_t address[6], uint8_t addr_type)
{
    (void)address;
    (void)addr_type;
    return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t pxa_bt_radio_disconnect(void) { return ESP_ERR_NOT_SUPPORTED; }

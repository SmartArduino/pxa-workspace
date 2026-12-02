#include "radio.h"
#include "radio_bluedroid_peer.h"

#include <stdatomic.h>
#include <string.h>
#include "esp_bt.h"
#include "esp_bt_main.h"
#include "esp_gap_ble_api.h"
#include "esp_gap_bt_api.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"

enum { PARAM_OK = 1, PARAM_ERROR = 2, CLASSIC_DONE = 4, BLE_STOP_OK = 8, BLE_STOP_ERROR = 16 };
static EventGroupHandle_t events;
static atomic_uint scan_token;
static atomic_uchar scan_transport;
/* Only command dispatcher accesses stop_wait. A timed-out stop must be drained
 * before reusing Bluedroid's untagged GAP callbacks for a subsequent scan. */
static EventBits_t stop_wait;
static bool configured;
static bool controller_owned;

uint8_t pxa_bt_radio_capabilities(void)
{
    return PXA_BT_RADIO_BLE | PXA_BT_RADIO_CLASSIC;
}

bool pxa_bt_radio_is_on(void)
{
    return controller_owned && esp_bt_controller_get_status() == ESP_BT_CONTROLLER_STATUS_ENABLED;
}

static void finish_scan(esp_err_t status, EventBits_t signal)
{
    uint32_t token = atomic_exchange(&scan_token, 0);
    if (signal) xEventGroupSetBits(events, signal);
    if (token) pxa_bt_radio_scan_done(token, status);
}

static void ble_event(esp_gap_ble_cb_event_t event, esp_ble_gap_cb_param_t *param)
{
    pxa_bt_peer_ble_event(event, param);
    switch (event) {
    case ESP_GAP_BLE_SCAN_PARAM_SET_COMPLETE_EVT:
        xEventGroupSetBits(events, param->scan_param_cmpl.status == ESP_BT_STATUS_SUCCESS
                                   ? PARAM_OK : PARAM_ERROR);
        break;
    case ESP_GAP_BLE_SCAN_START_COMPLETE_EVT:
        if (param->scan_start_cmpl.status != ESP_BT_STATUS_SUCCESS) finish_scan(ESP_FAIL, 0);
        break;
    case ESP_GAP_BLE_SCAN_STOP_COMPLETE_EVT: {
        bool ok = param->scan_stop_cmpl.status == ESP_BT_STATUS_SUCCESS;
        if (ok) finish_scan(ESP_OK, BLE_STOP_OK);
        else xEventGroupSetBits(events, BLE_STOP_ERROR);
        break;
    }
    case ESP_GAP_BLE_SCAN_RESULT_EVT: {
        uint32_t token = atomic_load(&scan_token);
        if (!token || atomic_load(&scan_transport) != PXA_BT_RADIO_BLE) break;
        const struct ble_scan_result_evt_param *dev = &param->scan_rst;
        if (dev->search_evt == ESP_GAP_SEARCH_INQ_CMPL_EVT) {
            finish_scan(ESP_OK, 0);
        } else if (dev->search_evt == ESP_GAP_SEARCH_INQ_RES_EVT) {
            if (dev->adv_data_len + dev->scan_rsp_len > sizeof(dev->ble_adv)) break;
            size_t name_len;
            const uint8_t *name = pxa_bt_radio_name(dev->ble_adv, dev->adv_data_len, &name_len);
            /* A peer can advertise a shortened name and send its complete name
             * in the active scan response. The AD type immediately precedes the value. */
            if (dev->scan_rsp_len && (!name || name[-1] == 0x08)) {
                size_t rsp_len;
                const uint8_t *rsp = pxa_bt_radio_name(dev->ble_adv + dev->adv_data_len,
                                                      dev->scan_rsp_len, &rsp_len);
                if (rsp && (!name || rsp[-1] == 0x09)) {
                    name = rsp;
                    name_len = rsp_len;
                }
            }
            pxa_bt_radio_result(token, PXA_BT_RADIO_BLE, dev->bda, dev->ble_addr_type,
                                dev->rssi, name, name_len, dev->ble_evt_type == ESP_BLE_EVT_CONN_ADV ||
                                dev->ble_evt_type == ESP_BLE_EVT_CONN_DIR_ADV);
        }
        break;
    }
    default:
        break;
    }
}

static void classic_event(esp_bt_gap_cb_event_t event, esp_bt_gap_cb_param_t *param)
{
    pxa_bt_peer_classic_event(event, param);
    if (atomic_load(&scan_transport) != PXA_BT_RADIO_CLASSIC) return;
    if (event == ESP_BT_GAP_DISC_STATE_CHANGED_EVT) {
        if (param->disc_st_chg.state == ESP_BT_GAP_DISCOVERY_STOPPED) {
            finish_scan(ESP_OK, CLASSIC_DONE);
        }
        return;
    }
    uint32_t token = atomic_load(&scan_token);
    if (!token || event != ESP_BT_GAP_DISC_RES_EVT) return;
    const struct disc_res_param *dev = &param->disc_res;
    const uint8_t *name = NULL;
    size_t name_len = 0;
    int8_t rssi = INT8_MIN;
    for (int i = 0; i < dev->num_prop; ++i) {
        const esp_bt_gap_dev_prop_t *prop = &dev->prop[i];
        if (!prop->val || prop->len <= 0) continue;
        if (prop->type == ESP_BT_GAP_DEV_PROP_RSSI) {
            rssi = *(const int8_t *)prop->val;
        } else if (prop->type == ESP_BT_GAP_DEV_PROP_BDNAME) {
            name = prop->val;
            name_len = strnlen((const char *)name, prop->len);
        } else if (prop->type == ESP_BT_GAP_DEV_PROP_EIR && !name) {
            name = pxa_bt_radio_name(prop->val, prop->len, &name_len);
        }
    }
    pxa_bt_radio_result(token, PXA_BT_RADIO_CLASSIC, dev->bda, 0, rssi, name, name_len, false);
}

static esp_err_t wait_stop(void)
{
    EventBits_t bits = xEventGroupWaitBits(events, stop_wait, pdTRUE, pdFALSE,
                                           pdMS_TO_TICKS(5000));
    if (!(bits & stop_wait)) return ESP_ERR_TIMEOUT;
    stop_wait = 0;
    /* Natural completion can race a stop of an already idle scanner. */
    if ((bits & BLE_STOP_ERROR) && atomic_load(&scan_token)) return ESP_FAIL;
    return ESP_OK;
}

esp_err_t pxa_bt_radio_cancel(void)
{
    if (stop_wait) return wait_stop();
    if (!atomic_load(&scan_token)) return ESP_OK;
    bool ble = atomic_load(&scan_transport) == PXA_BT_RADIO_BLE;
    esp_err_t err = ble ? esp_ble_gap_stop_scanning() : esp_bt_gap_cancel_discovery();
    if (err != ESP_OK) return err;
    stop_wait = ble ? BLE_STOP_OK | BLE_STOP_ERROR : CLASSIC_DONE;
    return wait_stop();
}

static esp_err_t power_off(void)
{
    if (!events) return ESP_OK;
    esp_err_t err;
    if (controller_owned && esp_bluedroid_get_status() == ESP_BLUEDROID_STATUS_ENABLED) {
        /* Host disable is the final barrier even if GAP cancel did not complete. */
        (void)pxa_bt_radio_cancel();
        (void)pxa_bt_peer_stop();
        err = esp_bluedroid_disable();
        if (err != ESP_OK) return err;
        configured = false;
        stop_wait = 0;
        atomic_store(&scan_token, 0);
    }
    if (controller_owned && esp_bluedroid_get_status() == ESP_BLUEDROID_STATUS_INITIALIZED) {
        err = esp_bluedroid_deinit();
        if (err != ESP_OK) return err;
    }
    if (pxa_bt_radio_is_on()) {
        err = esp_bt_controller_disable();
        if (err != ESP_OK) return err;
    }
#if PXA_BT_S31_CONTROLLER_RESTART
    if (controller_owned && esp_bt_controller_get_status() == ESP_BT_CONTROLLER_STATUS_INITED) {
        err = esp_bt_controller_deinit();
        if (err != ESP_OK) return err;
        controller_owned = false;
    }
#endif
    pxa_bt_peer_reset(NULL);
    vEventGroupDelete(events);
    events = NULL;
    return ESP_OK;
}

static esp_err_t power_on(void)
{
    esp_err_t err;
    if (!controller_owned) {
        /* Some S31 controller releases cannot unwind a partial DMA-pool
         * allocation. Check the same heap capabilities that the driver uses. */
        const uint32_t caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA | MALLOC_CAP_8BIT;
        const size_t available = heap_caps_get_free_size(caps);
        const size_t largest = heap_caps_get_largest_free_block(caps);
        if (available < 80u * 1024u || largest < 16u * 1024u) {
            ESP_LOGW("PxaBluetooth", "Controller needs DMA SRAM: free=%u largest=%u",
                     (unsigned)available, (unsigned)largest);
            return ESP_ERR_NO_MEM;
        }
        esp_bt_controller_config_t cfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
        err = esp_bt_controller_init(&cfg);
        if (err != ESP_OK) return err;
        controller_owned = true;
    }
    err = esp_bt_controller_enable(ESP_BT_MODE_BTDM);
    if (err != ESP_OK) return err;
    esp_bluedroid_config_t cfg = BT_BLUEDROID_INIT_CONFIG_DEFAULT();
    err = esp_bluedroid_init_with_cfg(&cfg);
    if (err != ESP_OK) return err;
    err = esp_bluedroid_enable();
    if (err != ESP_OK) return err;
    err = esp_bt_gap_register_callback(classic_event);
    if (err != ESP_OK) return err;
    err = esp_ble_gap_register_callback(ble_event);
    if (err != ESP_OK) return err;
    err = esp_bt_gap_set_scan_mode(ESP_BT_NON_CONNECTABLE, ESP_BT_NON_DISCOVERABLE);
    if (err != ESP_OK) return err;
    esp_ble_scan_params_t params = {
        .scan_type = BLE_SCAN_TYPE_ACTIVE,
        .own_addr_type = BLE_ADDR_TYPE_PUBLIC,
        .scan_filter_policy = BLE_SCAN_FILTER_ALLOW_ALL,
        .scan_interval = 0x80, .scan_window = 0x20,
        .scan_duplicate = BLE_SCAN_DUPLICATE_ENABLE,
    };
    err = esp_ble_gap_set_scan_params(&params);
    if (err != ESP_OK) return err;
    EventBits_t bits = xEventGroupWaitBits(events, PARAM_OK | PARAM_ERROR, pdTRUE,
                                           pdFALSE, pdMS_TO_TICKS(5000));
    if (bits & PARAM_OK) {
        configured = true;
        return ESP_OK;
    }
    return bits & PARAM_ERROR ? ESP_FAIL : ESP_ERR_TIMEOUT;
}

esp_err_t pxa_bt_radio_power(bool enabled)
{
    if (!enabled) return power_off();
    if (configured) return ESP_OK;
    if (events) {
        esp_err_t err = power_off();
        if (err != ESP_OK) return err;
    }
    if (esp_bluedroid_get_status() != ESP_BLUEDROID_STATUS_UNINITIALIZED ||
        (!controller_owned && esp_bt_controller_get_status() != ESP_BT_CONTROLLER_STATUS_IDLE)) {
        return ESP_ERR_INVALID_STATE;
    }
    events = xEventGroupCreate();
    if (!events) return ESP_ERR_NO_MEM;
    pxa_bt_peer_reset(events);
    esp_err_t err = power_on();
    if (err != ESP_OK) {
        esp_err_t cleanup = power_off();
        if (cleanup != ESP_OK) return cleanup;
    }
    return err;
}

esp_err_t pxa_bt_radio_scan(uint8_t transport, uint8_t seconds, uint32_t token)
{
    if (transport != PXA_BT_RADIO_BLE && transport != PXA_BT_RADIO_CLASSIC) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    if (!seconds || !token) return ESP_ERR_INVALID_ARG;
    /* Classic inquiry duration is encoded in 1.28 s units (1..0x30). */
    unsigned units = (seconds * 100u + 127u) / 128u;
    if (transport == PXA_BT_RADIO_CLASSIC && units > 0x30) return ESP_ERR_INVALID_ARG;
    if (!configured || atomic_load(&scan_token)) return ESP_ERR_INVALID_STATE;
    if (stop_wait) {
        esp_err_t err = wait_stop();
        if (err != ESP_OK) return err;
    }
    xEventGroupClearBits(events, CLASSIC_DONE | BLE_STOP_OK | BLE_STOP_ERROR);
    atomic_store(&scan_transport, transport);
    atomic_store(&scan_token, token);
    esp_err_t err = transport == PXA_BT_RADIO_BLE
                    ? esp_ble_gap_start_scanning(seconds)
                    : esp_bt_gap_start_discovery(ESP_BT_INQ_MODE_GENERAL_INQUIRY, units, 0);
    if (err != ESP_OK) atomic_store(&scan_token, 0);
    return err;
}

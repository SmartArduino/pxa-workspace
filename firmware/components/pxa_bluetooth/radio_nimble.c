#include "radio.h"
#include "sdkconfig.h"

#include <stdatomic.h>
#include <string.h>
#if CONFIG_BT_CONTROLLER_ENABLED
#include "esp_bt.h"
#else
#include "radio_p4_hci.h"
#endif
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "hogp.h"
#include "esp_log.h"
#include "host/ble_gap.h"
#include "host/ble_gatt.h"
#include "host/ble_sm.h"
#include "os/os_mbuf.h"
#include "host/ble_hs.h"
#include "host/util/util.h"
#include "nimble/nimble_port.h"

enum { SYNC_OK = 1, SYNC_ERROR = 2 };
static EventGroupHandle_t events;
static _Atomic(TaskHandle_t) stopping_task;
static atomic_uint scan_token;
static bool port_initialized;
static bool host_running;

#define HOGP_CENTRAL (CONFIG_BT_NIMBLE_ROLE_CENTRAL && CONFIG_BT_NIMBLE_GATT_CLIENT && CONFIG_BT_NIMBLE_SECURITY_ENABLE)
#if HOGP_CENTRAL
static atomic_uint link_handle = BLE_HS_CONN_HANDLE_NONE;
static atomic_bool link_active, cancel_link;
static uint8_t peer_address[6], peer_type;
static uint16_t hid_end;
void ble_store_config_init(void);
static void link_down(esp_err_t status);
#endif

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
#if HOGP_CENTRAL
    link_down(ESP_FAIL);
#endif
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
#if HOGP_CENTRAL
        link_down(ESP_OK);
#endif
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
#if HOGP_CENTRAL
        ble_hs_cfg.sm_io_cap = BLE_HS_IO_NO_INPUT_OUTPUT;
        ble_hs_cfg.sm_bonding = 1;
        ble_hs_cfg.sm_our_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
        ble_hs_cfg.sm_their_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
        ble_hs_cfg.store_status_cb = ble_store_util_status_rr;
        ble_store_config_init();
#endif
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

/* The service owns the stored local name. */
uint8_t pxa_bt_radio_visibility_capabilities(void) { return 0; }
uint8_t pxa_bt_radio_link_capabilities(void)
{
#if HOGP_CENTRAL
    return PXA_BT_RADIO_BLE;
#else
    return 0;
#endif
}

esp_err_t pxa_bt_radio_set_name(const char *name)
{
    (void)name;
    return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t pxa_bt_radio_set_visible(uint8_t transports)
{
    return transports ? ESP_ERR_NOT_SUPPORTED : ESP_OK;
}

#if HOGP_CENTRAL

static void link_down(esp_err_t status)
{
    atomic_store(&link_handle, BLE_HS_CONN_HANDLE_NONE);
    pxa_hogp_reset();
    if (atomic_exchange(&link_active, false))
        pxa_bt_radio_link_changed(peer_address, peer_type, false, status);
}

static int report_map_read(uint16_t conn, const struct ble_gatt_error *error,
                           struct ble_gatt_attr *attr, void *arg)
{
    if (conn != atomic_load(&link_handle)) return 0;
    uint16_t handle = (uintptr_t)arg;
    if (error->status == BLE_HS_EDONE) {
        pxa_hogp_read(handle, NULL, 0, true);
    } else if (!error->status && attr && attr->om) {
        uint8_t data[PXA_HID_MAP_MAX];
        uint16_t length;
        if (!ble_hs_mbuf_to_flat(attr->om, data, sizeof(data), &length))
            pxa_hogp_read(handle, data, length, false);
        else
            pxa_hogp_read(handle, NULL, 0, false);
    } else {
        pxa_hogp_read(handle, NULL, 0, false);
    }
    return 0;
}

static int report_reference_read(uint16_t conn, const struct ble_gatt_error *error,
                                 struct ble_gatt_attr *attr, void *arg)
{
    if (conn != atomic_load(&link_handle)) return 0;
    uint8_t data[2];
    uint16_t length;
    bool ok = !error->status && attr && attr->om &&
              !ble_hs_mbuf_to_flat(attr->om, data, sizeof(data), &length);
    pxa_hogp_read((uintptr_t)arg, ok ? data : NULL, ok ? length : 0, ok);
    return 0;
}

static bool read_attribute(uint16_t handle, bool map)
{
    unsigned conn = atomic_load(&link_handle);
    void *arg = (void *)(uintptr_t)handle;
    return map ? ble_gattc_read_long(conn, handle, 0, report_map_read, arg) == 0 :
                 ble_gattc_read(conn, handle, report_reference_read, arg) == 0;
}

static int found_descriptor(uint16_t conn, const struct ble_gatt_error *error, uint16_t value,
                            const struct ble_gatt_dsc *descriptor, void *arg)
{
    (void)value;
    (void)arg;
    if (conn != atomic_load(&link_handle)) return 0;
    if (!error->status)
        pxa_hogp_descriptor(ble_uuid_u16(&descriptor->uuid.u), descriptor->handle);
    else
        pxa_hogp_descriptors_done(error->status == BLE_HS_EDONE);
    return 0;
}

static bool discover_descriptors(uint16_t value, uint16_t end)
{
    return ble_gattc_disc_all_dscs(atomic_load(&link_handle), value, end, found_descriptor, NULL) == 0;
}

static int subscribed(uint16_t conn, const struct ble_gatt_error *error,
                      struct ble_gatt_attr *attr, void *arg)
{
    (void)attr;
    (void)arg;
    if (conn == atomic_load(&link_handle)) pxa_hogp_subscribed(error->status == 0);
    return 0;
}

static bool subscribe(uint16_t value, uint16_t cccd)
{
    (void)value;
    const uint8_t notify[] = {1, 0};
    return ble_gattc_write_flat(atomic_load(&link_handle), cccd, notify, sizeof(notify), subscribed, NULL) == 0;
}

static bool secure(void)
{
    unsigned conn = atomic_load(&link_handle);
    struct ble_gap_conn_desc descriptor;
    if (!ble_gap_conn_find(conn, &descriptor) && descriptor.sec_state.encrypted) {
        pxa_hogp_secured(true);
        return true;
    }
    int rc = ble_gap_security_initiate(conn);
    if (rc && rc != BLE_HS_EALREADY) ESP_LOGW("pxa_hogp", "Security initiate failed: %d", rc);
    return rc == 0 || rc == BLE_HS_EALREADY;
}

static void remember_gamepad(void)
{
    struct ble_gap_conn_desc descriptor;
    if (ble_gap_conn_find(atomic_load(&link_handle), &descriptor)) return;
    const ble_addr_t *identity = &descriptor.peer_id_addr;
    uint8_t address[6];
    for (size_t i = 0; i < sizeof(address); ++i) address[i] = identity->val[5 - i];
    pxa_bt_radio_remember_gamepad(address, identity->type);
}

static int found_characteristic(uint16_t conn, const struct ble_gatt_error *error,
                                const struct ble_gatt_chr *characteristic, void *arg)
{
    (void)arg;
    if (conn != atomic_load(&link_handle)) return 0;
    if (!error->status)
        pxa_hogp_characteristic(ble_uuid_u16(&characteristic->uuid.u), characteristic->def_handle,
                               characteristic->val_handle, characteristic->properties & BLE_GATT_CHR_PROP_NOTIFY);
    else
        pxa_hogp_characteristics_done(error->status == BLE_HS_EDONE);
    return 0;
}

static int found_service(uint16_t conn, const struct ble_gatt_error *error,
                         const struct ble_gatt_svc *service, void *arg)
{
    (void)arg;
    static const pxa_hogp_ops_t ops = { secure, read_attribute, discover_descriptors, subscribe, remember_gamepad };
    static uint16_t hid_start;
    if (conn != atomic_load(&link_handle)) return 0;
    if (!error->status && !hid_end) {
        hid_start = service->start_handle;
        hid_end = service->end_handle;
    } else if (error->status == BLE_HS_EDONE && hid_end && pxa_hogp_begin(&ops, hid_end)) {
        if (ble_gattc_disc_all_chrs(conn, hid_start, hid_end, found_characteristic, NULL))
            pxa_hogp_characteristics_done(false);
    } else if (error->status && !hid_end) {
        ESP_LOGI("pxa_hogp", "HID service discovery ended: %d", error->status);
        pxa_bt_radio_input_changed(error->status == BLE_HS_EDONE ? PXSYS_BT_INPUT_UNSUPPORTED :
                                                                  PXSYS_BT_INPUT_FAILED);
    }
    return 0;
}

static int exchanged_mtu(uint16_t conn, const struct ble_gatt_error *error, uint16_t mtu, void *arg)
{
    (void)error;
    (void)mtu;
    (void)arg;
    if (conn == atomic_load(&link_handle) && !atomic_load(&cancel_link)) {
        int rc = ble_gattc_disc_svc_by_uuid(conn, BLE_UUID16_DECLARE(HOGP_SERVICE), found_service, NULL);
        if (rc) {
            ESP_LOGW("pxa_hogp", "Starting HID discovery failed: %d", rc);
            pxa_bt_radio_input_changed(PXSYS_BT_INPUT_FAILED);
        }
    }
    return 0;
}

static int peer_event(struct ble_gap_event *event, void *arg)
{
    (void)arg;
    switch (event->type) {
    case BLE_GAP_EVENT_CONNECT:
        if (event->connect.status) {
            link_down(atomic_load(&cancel_link) ? ESP_OK : ESP_FAIL);
        } else {
            unsigned conn = event->connect.conn_handle;
            atomic_store(&link_handle, conn);
            if (atomic_load(&cancel_link)) {
                int rc = ble_gap_terminate(conn, BLE_ERR_REM_USER_CONN_TERM);
                if (rc == 0 || rc == BLE_HS_EALREADY || rc == BLE_HS_ENOTCONN) break;
            }
            pxa_bt_radio_link_changed(peer_address, peer_type, true, ESP_OK);
            pxa_bt_radio_input_changed(PXSYS_BT_INPUT_CONFIGURING);
            hid_end = 0;
            if (ble_gattc_exchange_mtu(conn, exchanged_mtu, NULL))
                exchanged_mtu(conn, NULL, 0, NULL);
        }
        break;
    case BLE_GAP_EVENT_DISCONNECT: {
        int reason = event->disconnect.reason;
        link_down(reason == BLE_HS_HCI_ERR(BLE_ERR_CONN_SPVN_TMO) ? ESP_ERR_TIMEOUT : ESP_OK);
        break;
    }
    case BLE_GAP_EVENT_ENC_CHANGE:
        if (event->enc_change.conn_handle == atomic_load(&link_handle)) {
            if (event->enc_change.status)
                ESP_LOGW("pxa_hogp", "Link encryption failed: %d", event->enc_change.status);
            pxa_hogp_secured(event->enc_change.status == 0);
        }
        break;
    case BLE_GAP_EVENT_NOTIFY_RX: {
        uint8_t data[PXA_HID_REPORT_MAX];
        uint16_t length;
        if (event->notify_rx.conn_handle == atomic_load(&link_handle) &&
            OS_MBUF_PKTLEN(event->notify_rx.om) <= sizeof(data) &&
            !ble_hs_mbuf_to_flat(event->notify_rx.om, data, sizeof(data), &length))
            pxa_hogp_input(event->notify_rx.attr_handle, data, length);
        break;
    }
    default: break;
    }
    return 0;
}

esp_err_t pxa_bt_radio_connect(const uint8_t address[6], uint8_t addr_type, bool background)
{
    if (addr_type > BLE_ADDR_RANDOM_ID) return ESP_ERR_INVALID_ARG;
    uint8_t own_type;
    if (!host_running || !ble_hs_synced() || ble_hs_id_infer_auto(0, &own_type))
        return ESP_ERR_INVALID_STATE;
    ble_addr_t addr = { .type = addr_type };
    for (size_t i = 0; i < sizeof(addr.val); ++i) addr.val[i] = address[5 - i];
    memcpy(peer_address, address, sizeof(peer_address));
    peer_type = addr_type;
    atomic_store(&cancel_link, false);
    atomic_store(&link_active, true);
    const struct ble_gap_conn_params *params = NULL;
#if CONFIG_IDF_TARGET_ESP32P4
    // The hosted radio also serves 2.4 GHz Wi-Fi. Limit the initiator's
    // listen window when looking for an absent saved peer in the background.
    static const struct ble_gap_conn_params reconnect_params = {
        .scan_itvl = BLE_GAP_SCAN_ITVL_MS(100),
        .scan_window = BLE_GAP_SCAN_WIN_MS(10),
        .itvl_min = BLE_GAP_INITIAL_CONN_ITVL_MIN,
        .itvl_max = BLE_GAP_INITIAL_CONN_ITVL_MAX,
        .latency = BLE_GAP_INITIAL_CONN_LATENCY,
        .supervision_timeout = BLE_GAP_INITIAL_SUPERVISION_TIMEOUT,
        .min_ce_len = BLE_GAP_INITIAL_CONN_MIN_CE_LEN,
        .max_ce_len = BLE_GAP_INITIAL_CONN_MAX_CE_LEN,
    };
    if (background) params = &reconnect_params;
#else
    (void)background;
#endif
    int rc = ble_gap_connect(own_type, &addr, 15000, params, peer_event, NULL);
    if (rc == 0) return ESP_OK;
    atomic_store(&link_active, false);
    return rc == BLE_HS_ENOMEM ? ESP_ERR_NO_MEM : ESP_FAIL;
}

esp_err_t pxa_bt_radio_disconnect(void)
{
    atomic_store(&cancel_link, true);
    unsigned conn = atomic_load(&link_handle);
    int rc = conn == BLE_HS_CONN_HANDLE_NONE ? ble_gap_conn_cancel() :
             ble_gap_terminate(conn, BLE_ERR_REM_USER_CONN_TERM);
    if (rc == BLE_HS_EALREADY && conn == BLE_HS_CONN_HANDLE_NONE) {
        conn = atomic_load(&link_handle);
        if (conn != BLE_HS_CONN_HANDLE_NONE)
            rc = ble_gap_terminate(conn, BLE_ERR_REM_USER_CONN_TERM);
    }
    if (rc == 0 || rc == BLE_HS_EALREADY || rc == BLE_HS_ENOTCONN) return ESP_OK;
    atomic_store(&cancel_link, false);
    return ESP_FAIL;
}
#else

esp_err_t pxa_bt_radio_connect(const uint8_t address[6], uint8_t addr_type, bool background)
{
    (void)address;
    (void)addr_type;
    (void)background;
    return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t pxa_bt_radio_disconnect(void) { return ESP_ERR_NOT_SUPPORTED; }
#endif

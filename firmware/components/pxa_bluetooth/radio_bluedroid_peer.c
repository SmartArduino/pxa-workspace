// SPDX-License-Identifier: Apache-2.0
#include "radio.h"
#include "radio_bluedroid_peer.h"
#include "hogp.h"

#include <stdatomic.h>
#include <string.h>
#include "esp_gattc_api.h"
#include "esp_gatt_common_api.h"
#include "pxsys/bluetooth.h"
#include "pxsys/types.h"

#define BLE_PEER (CONFIG_BT_GATTC_ENABLE && CONFIG_BT_BLE_42_ADV_EN)

/* Share the scanner's event group. Bits 0..4 belong to scan/stop. Each SDK
 * completion has its own bit, so e.g. a late registration cannot finish a stop. */
enum {
    EIR_SET = 1 << 5, GATT_REGISTERED = 1 << 6, ADV_SET = 1 << 7,
    RESPONSE_SET = 1 << 8, ADV_STARTED = 1 << 9, ADV_STOPPED = 1 << 10,
    LINK_DONE = 1 << 11, LINK_STOP_FAILED = 1 << 12
};
static EventGroupHandle_t events;
static atomic_uint failed;
static EventBits_t timed_out;
static char local_name[PXSYS_BT_NAME_MAX];
static bool classic_visible;

static void complete(EventBits_t bit, bool ok)
{
    if (ok) atomic_fetch_and(&failed, ~bit);
    else atomic_fetch_or(&failed, bit);
    xEventGroupSetBits(events, bit);
}

static esp_err_t wait_completion(EventBits_t bit, esp_err_t submit)
{
    if (submit != ESP_OK) return submit;
    if (!(xEventGroupWaitBits(events, bit, pdTRUE, pdFALSE, pdMS_TO_TICKS(5000)) & bit)) {
        /* Bluedroid doesn't tag GAP replies. Only the host shutdown barrier
         * can safely discard an unacknowledged request and its late callback. */
        timed_out |= bit;
        return ESP_ERR_TIMEOUT;
    }
    return (atomic_load(&failed) & bit) ? ESP_FAIL : ESP_OK;
}

void pxa_bt_peer_classic_event(esp_bt_gap_cb_event_t event, esp_bt_gap_cb_param_t *param)
{
    if (event == ESP_BT_GAP_CONFIG_EIR_DATA_EVT)
        complete(EIR_SET, param->config_eir_data.stat == ESP_BT_STATUS_SUCCESS);
}

static esp_err_t set_classic_visible(bool visible)
{
    if (visible == classic_visible) return ESP_OK;
    if (visible) {
        esp_bt_eir_data_t eir = { .include_name = true };
        esp_err_t err = wait_completion(EIR_SET, esp_bt_gap_config_eir_data(&eir));
        if (err != ESP_OK) return err;
    }
    /* Enable inquiry scan only. Classic profile connections are not exposed. */
    esp_err_t err = esp_bt_gap_set_scan_mode(ESP_BT_NON_CONNECTABLE,
                            visible ? ESP_BT_GENERAL_DISCOVERABLE : ESP_BT_NON_DISCOVERABLE);
    if (err == ESP_OK) classic_visible = visible;
    return err;
}

#if BLE_PEER

static atomic_uchar gatt_if = ESP_GATT_IF_NONE;
static atomic_bool advertising, accepting;
typedef enum { IDLE, OPENING, LINKED, CANCELLING, CLOSING } link_state_t;
static portMUX_TYPE link_lock = portMUX_INITIALIZER_UNLOCKED;
static struct {
    link_state_t state;
    esp_bd_addr_t address;
    uint8_t type;
} link;

#if CONFIG_BT_BLE_SMP_ENABLE
static esp_bt_uuid_t hid_uuid = { .len = ESP_UUID_LEN_16, .uuid.uuid16 = HOGP_SERVICE };
static struct {
    bool outgoing;
    uint8_t type;
    uint16_t conn, start, end, notify, cccd;
    esp_bd_addr_t address;
} hid_peer;

static void remember_gamepad(void)
{
    pxa_bt_radio_remember_gamepad(hid_peer.address, hid_peer.type);
}

static bool secure_gamepad(void)
{
    uint8_t auth = ESP_LE_AUTH_REQ_SC_BOND;
    uint8_t io = ESP_IO_CAP_NONE;
    uint8_t keys = ESP_BLE_ENC_KEY_MASK | ESP_BLE_ID_KEY_MASK;
    uint8_t key_size = 16;
    bool configured =
        esp_ble_gap_set_security_param(ESP_BLE_SM_AUTHEN_REQ_MODE, &auth, sizeof(auth)) == ESP_OK &&
        esp_ble_gap_set_security_param(ESP_BLE_SM_IOCAP_MODE, &io, sizeof(io)) == ESP_OK &&
        esp_ble_gap_set_security_param(ESP_BLE_SM_SET_INIT_KEY, &keys, sizeof(keys)) == ESP_OK &&
        esp_ble_gap_set_security_param(ESP_BLE_SM_SET_RSP_KEY, &keys, sizeof(keys)) == ESP_OK &&
        esp_ble_gap_set_security_param(ESP_BLE_SM_MAX_KEY_SIZE, &key_size, sizeof(key_size)) == ESP_OK;
    /* The GATT auth requirement starts security and resumes the read once
     * encrypted, including when reconnecting with a saved key. */
    if (configured) pxa_hogp_secured(true);
    return configured;
}

static bool read_hid(uint16_t handle, bool map)
{
    esp_gatt_if_t interface = atomic_load(&gatt_if);
    return (map ? esp_ble_gattc_read_char(interface, hid_peer.conn, handle, ESP_GATT_AUTH_REQ_NO_MITM) :
                  esp_ble_gattc_read_char_descr(interface, hid_peer.conn, handle, ESP_GATT_AUTH_REQ_NO_MITM)) == ESP_OK;
}

static bool get_hid_descriptors(uint16_t value, uint16_t end)
{
    static const uint16_t uuids[] = { HOGP_CCCD, HOGP_REFERENCE };
    for (unsigned i = 0; i < sizeof(uuids) / sizeof(uuids[0]); ++i) {
        esp_bt_uuid_t uuid = { .len = ESP_UUID_LEN_16, .uuid.uuid16 = uuids[i] };
        esp_gattc_descr_elem_t entry;
        uint16_t count = 1;
        if (esp_ble_gattc_get_descr_by_char_handle(atomic_load(&gatt_if), hid_peer.conn, value,
                                                   uuid, &entry, &count) == ESP_GATT_OK &&
            count && entry.handle > value && entry.handle <= end)
            pxa_hogp_descriptor(uuids[i], entry.handle);
    }
    pxa_hogp_descriptors_done(true);
    return true;
}

static bool subscribe_hid(uint16_t value, uint16_t cccd)
{
    hid_peer.notify = value;
    hid_peer.cccd = cccd;
    return esp_ble_gattc_register_for_notify(atomic_load(&gatt_if), hid_peer.address, value) == ESP_OK;
}

static void read_cached_hid_characteristics(esp_gatt_if_t interface)
{
    static const pxa_hogp_ops_t ops = { secure_gamepad, read_hid, get_hid_descriptors, subscribe_hid, remember_gamepad };
    if (!hid_peer.start || !pxa_hogp_begin(&ops, hid_peer.end)) return;
    unsigned offset;
    for (offset = 0; offset < 64; ++offset) {
        uint16_t count = 1;
        esp_gattc_char_elem_t entry;
        if (esp_ble_gattc_get_all_char(interface, hid_peer.conn, hid_peer.start, hid_peer.end,
                                      &entry, &count, offset) != ESP_GATT_OK || !count) break;
        pxa_hogp_characteristic(entry.uuid.len == ESP_UUID_LEN_16 ? entry.uuid.uuid.uuid16 : 0,
                               entry.char_handle - 1, entry.char_handle,
                               entry.properties & ESP_GATT_CHAR_PROP_BIT_NOTIFY);
    }
    pxa_hogp_characteristics_done(offset < 64);
}

static void hid_gatt_event(esp_gattc_cb_event_t event, esp_gatt_if_t interface,
                           esp_ble_gattc_cb_param_t *param)
{
    if (!hid_peer.outgoing) return;
    switch (event) {
    case ESP_GATTC_DIS_SRVC_CMPL_EVT:
        if (param->dis_srvc_cmpl.conn_id == hid_peer.conn && param->dis_srvc_cmpl.status == ESP_GATT_OK) {
            if (esp_ble_gatt_set_local_mtu(128) != ESP_OK ||
                esp_ble_gattc_send_mtu_req(interface, hid_peer.conn) != ESP_OK)
                (void)esp_ble_gattc_search_service(interface, hid_peer.conn, &hid_uuid);
        }
        break;
    case ESP_GATTC_CFG_MTU_EVT:
        if (param->cfg_mtu.conn_id == hid_peer.conn)
            (void)esp_ble_gattc_search_service(interface, hid_peer.conn, &hid_uuid);
        break;
    case ESP_GATTC_SEARCH_RES_EVT:
        if (param->search_res.conn_id == hid_peer.conn && !hid_peer.start) {
            hid_peer.start = param->search_res.start_handle;
            hid_peer.end = param->search_res.end_handle;
        }
        break;
    case ESP_GATTC_SEARCH_CMPL_EVT:
        if (param->search_cmpl.conn_id == hid_peer.conn) {
            if (param->search_cmpl.status != ESP_GATT_OK)
                pxa_bt_radio_input_changed(PXSYS_BT_INPUT_FAILED);
            else if (!hid_peer.start)
                pxa_bt_radio_input_changed(PXSYS_BT_INPUT_UNSUPPORTED);
            else
                read_cached_hid_characteristics(interface);
        }
        break;
    case ESP_GATTC_READ_CHAR_EVT:
    case ESP_GATTC_READ_DESCR_EVT:
        if (param->read.conn_id == hid_peer.conn) {
            bool ok = param->read.status == ESP_GATT_OK;
            pxa_hogp_read(param->read.handle, ok ? param->read.value : NULL,
                          ok ? param->read.value_len : 0, ok);
        }
        break;
    case ESP_GATTC_REG_FOR_NOTIFY_EVT:
        if (param->reg_for_notify.handle == hid_peer.notify) {
            uint8_t enabled[] = {1, 0};
            if (param->reg_for_notify.status != ESP_GATT_OK ||
                esp_ble_gattc_write_char_descr(interface, hid_peer.conn, hid_peer.cccd,
                    sizeof(enabled), enabled, ESP_GATT_WRITE_TYPE_RSP, ESP_GATT_AUTH_REQ_NO_MITM) != ESP_OK)
                pxa_hogp_subscribed(false);
        }
        break;
    case ESP_GATTC_WRITE_DESCR_EVT:
        if (param->write.conn_id == hid_peer.conn && param->write.handle == hid_peer.cccd)
            pxa_hogp_subscribed(param->write.status == ESP_GATT_OK);
        break;
    case ESP_GATTC_NOTIFY_EVT:
        if (param->notify.conn_id == hid_peer.conn)
            pxa_hogp_input(param->notify.handle, param->notify.value, param->notify.value_len);
        break;
    default: break;
    }
}
#endif

static void link_down(const uint8_t *address, bool physical, bool cancelled, esp_err_t status)
{
    uint8_t type;
    portENTER_CRITICAL(&link_lock);
    bool ours = link.state != IDLE && memcmp(address, link.address, 6) == 0 &&
                (physical || link.state == CANCELLING || (!cancelled && link.state == OPENING));
    if (ours) {
        type = link.type;
        if (link.state == CANCELLING) status = ESP_OK;
        link.state = IDLE;
    }
    portEXIT_CRITICAL(&link_lock);
    if (ours) {
#if CONFIG_BT_BLE_SMP_ENABLE
        hid_peer.outgoing = false;
        pxa_hogp_reset();
#endif
        pxa_bt_radio_link_changed(address, type, false, status);
        xEventGroupSetBits(events, LINK_DONE);
    }
}

static void stop_failed(const uint8_t *address, link_state_t previous)
{
    portENTER_CRITICAL(&link_lock);
    bool waiting = link.state == (previous == OPENING ? CANCELLING : CLOSING) &&
                   memcmp(address, link.address, 6) == 0;
    if (waiting) link.state = previous;
    portEXIT_CRITICAL(&link_lock);
    if (waiting) xEventGroupSetBits(events, LINK_STOP_FAILED);
}

static void connected(struct gattc_connect_evt_param *peer)
{
    /* The controller ends legacy advertising as soon as a peripheral connects. */
    bool invited = false;
    if (peer->link_role == 1) {
        atomic_store(&advertising, false);
        invited = atomic_exchange(&accepting, false);
    }
    bool accept, duplicate, cancelled;
    uint8_t type = peer->ble_addr_type;
    portENTER_CRITICAL(&link_lock);
    bool same = memcmp(link.address, peer->remote_bda, 6) == 0;
    accept = (link.state == IDLE && invited) || (link.state == OPENING && same);
    duplicate = link.state == LINKED && same;
    cancelled = link.state == CANCELLING && same;
    if (accept) {
        if (link.state == OPENING) type = link.type;
        memcpy(link.address, peer->remote_bda, 6);
        link.type = type;
        link.state = LINKED;
    } else if (cancelled) {
        link.state = CLOSING;
    }
    portEXIT_CRITICAL(&link_lock);
    if (accept) {
#if CONFIG_BT_BLE_SMP_ENABLE
        memset(&hid_peer, 0, sizeof(hid_peer));
        hid_peer.outgoing = peer->link_role == 0;
        hid_peer.type = type;
        hid_peer.conn = peer->conn_id;
        memcpy(hid_peer.address, peer->remote_bda, sizeof(hid_peer.address));
#endif
        pxa_bt_radio_link_changed(peer->remote_bda, type, true, ESP_OK);
#if CONFIG_BT_BLE_SMP_ENABLE
        if (hid_peer.outgoing) pxa_bt_radio_input_changed(PXSYS_BT_INPUT_CONFIGURING);
#endif
    } else if (!duplicate) {
        esp_err_t err = esp_ble_gap_disconnect(peer->remote_bda);
        if (cancelled && err != ESP_OK) {
            stop_failed(peer->remote_bda, LINKED);
            pxa_bt_radio_link_changed(peer->remote_bda, type, true, err);
        }
    }
}

static void gatt_event(esp_gattc_cb_event_t event, esp_gatt_if_t interface,
                       esp_ble_gattc_cb_param_t *param)
{
    switch (event) {
    case ESP_GATTC_REG_EVT:
        if (param->reg.status == ESP_GATT_OK) atomic_store(&gatt_if, interface);
        complete(GATT_REGISTERED, param->reg.status == ESP_GATT_OK);
        return;
    default:
        break;
    }
    if (interface != atomic_load(&gatt_if)) return;
#if CONFIG_BT_BLE_SMP_ENABLE
    hid_gatt_event(event, interface, param);
#endif
    switch (event) {
    case ESP_GATTC_CONNECT_EVT:
        connected(&param->connect);
        break;
    case ESP_GATTC_OPEN_EVT:
        if (param->open.status != ESP_GATT_OK && param->open.status != ESP_GATT_ALREADY_OPEN)
            link_down(param->open.remote_bda, false, false, ESP_FAIL);
        break;
    case ESP_GATTC_CANCEL_OPEN_EVT:
        if (param->cancel_open.status == ESP_GATT_OK)
            link_down(param->cancel_open.remote_bda, false, true, ESP_OK);
        else
            stop_failed(param->cancel_open.remote_bda, OPENING);
        break;
    case ESP_GATTC_DISCONNECT_EVT: {
        esp_gatt_conn_reason_t reason = param->disconnect.reason;
        esp_err_t err = ESP_FAIL;
        if (reason == ESP_GATT_CONN_TERMINATE_PEER_USER || reason == ESP_GATT_CONN_TERMINATE_LOCAL_HOST)
            err = ESP_OK;
        else if (reason == ESP_GATT_CONN_TIMEOUT || reason == ESP_GATT_CONN_LMP_TIMEOUT)
            err = ESP_ERR_TIMEOUT;
        link_down(param->disconnect.remote_bda, true, false, err);
        break;
    }
    default:
        break;
    }
}

static esp_err_t register_gatt(void)
{
    if (atomic_load(&gatt_if) != ESP_GATT_IF_NONE) return ESP_OK;
    esp_err_t err = esp_ble_gattc_register_callback(gatt_event);
    if (err != ESP_OK) return err;
    return wait_completion(GATT_REGISTERED, esp_ble_gattc_app_register(0));
}

void pxa_bt_peer_ble_event(esp_gap_ble_cb_event_t event, esp_ble_gap_cb_param_t *param)
{
    switch (event) {
    case ESP_GAP_BLE_ADV_DATA_RAW_SET_COMPLETE_EVT:
        complete(ADV_SET, param->adv_data_raw_cmpl.status == ESP_BT_STATUS_SUCCESS);
        break;
    case ESP_GAP_BLE_SCAN_RSP_DATA_RAW_SET_COMPLETE_EVT:
        complete(RESPONSE_SET, param->scan_rsp_data_raw_cmpl.status == ESP_BT_STATUS_SUCCESS);
        break;
    case ESP_GAP_BLE_ADV_START_COMPLETE_EVT:
        complete(ADV_STARTED, param->adv_start_cmpl.status == ESP_BT_STATUS_SUCCESS);
        break;
    case ESP_GAP_BLE_ADV_STOP_COMPLETE_EVT:
        complete(ADV_STOPPED, param->adv_stop_cmpl.status == ESP_BT_STATUS_SUCCESS);
        break;
#if CONFIG_BT_BLE_SMP_ENABLE
    case ESP_GAP_BLE_SEC_REQ_EVT:
        if (hid_peer.outgoing && hid_peer.start &&
            !memcmp(hid_peer.address, param->ble_security.ble_req.bd_addr, sizeof(hid_peer.address)))
            (void)esp_ble_gap_security_rsp(param->ble_security.ble_req.bd_addr, true);
        break;
#endif
    default:
        break;
    }
}

static esp_err_t set_ble_visible(bool visible)
{
    if (!visible) atomic_store(&accepting, false);
    if (visible == atomic_load(&advertising)) return ESP_OK;
    if (!visible) {
        esp_err_t err = wait_completion(ADV_STOPPED, esp_ble_gap_stop_advertising());
        /* A peer connecting concurrently also stops advertising. */
        if (err != ESP_OK && atomic_load(&advertising)) return err;
        atomic_store(&advertising, false);
        return ESP_OK;
    }
    portENTER_CRITICAL(&link_lock);
    bool idle = link.state == IDLE;
    portEXIT_CRITICAL(&link_lock);
    if (!idle) return ESP_ERR_INVALID_STATE;
    esp_err_t err = register_gatt();
    if (err != ESP_OK) return err;
    uint8_t flags[] = {2, ESP_BLE_AD_TYPE_FLAG, ESP_BLE_ADV_FLAG_GEN_DISC};
    err = wait_completion(ADV_SET, esp_ble_gap_config_adv_data_raw(flags, sizeof(flags)));
    if (err != ESP_OK) return err;
    size_t len = strlen(local_name);
    uint8_t response[31] = {(uint8_t)(len + 1), ESP_BLE_AD_TYPE_NAME_CMPL};
    memcpy(response + 2, local_name, len);
    err = wait_completion(RESPONSE_SET, esp_ble_gap_config_scan_rsp_data_raw(response, len + 2));
    if (err != ESP_OK) return err;
    esp_ble_adv_params_t params = {
        .adv_int_min = 0xa0, .adv_int_max = 0xf0, .adv_type = ADV_TYPE_IND,
        .own_addr_type = BLE_ADDR_TYPE_PUBLIC, .channel_map = ADV_CHNL_ALL,
        .adv_filter_policy = ADV_FILTER_ALLOW_SCAN_ANY_CON_ANY,
    };
    atomic_store(&accepting, true);
    atomic_store(&advertising, true);
    err = wait_completion(ADV_STARTED, esp_ble_gap_start_advertising(&params));
    if (err != ESP_OK) {
        atomic_store(&accepting, false);
        if (err != ESP_ERR_TIMEOUT) atomic_store(&advertising, false);
    }
    return err;
}

esp_err_t pxa_bt_radio_connect(const uint8_t address[6], uint8_t addr_type, bool background)
{
    (void)background;
    if (!address || addr_type > BLE_ADDR_TYPE_RPA_RANDOM) return ESP_ERR_INVALID_ARG;
    if (!events || timed_out || atomic_load(&advertising)) return ESP_ERR_INVALID_STATE;
    esp_err_t err = register_gatt();
    if (err != ESP_OK) return err;
    esp_bd_addr_t peer;
    memcpy(peer, address, sizeof(peer));
    portENTER_CRITICAL(&link_lock);
    if (link.state != IDLE) {
        portEXIT_CRITICAL(&link_lock);
        return ESP_ERR_INVALID_STATE;
    }
    memcpy(link.address, peer, sizeof(peer));
    link.type = addr_type;
    link.state = OPENING;
    portEXIT_CRITICAL(&link_lock);
    err = esp_ble_gattc_open(atomic_load(&gatt_if), peer, addr_type, true);
    if (err != ESP_OK) {
        portENTER_CRITICAL(&link_lock);
        link.state = IDLE;
        portEXIT_CRITICAL(&link_lock);
    }
    return err;
}

esp_err_t pxa_bt_radio_disconnect(void)
{
    if (!events) return ESP_OK;
    xEventGroupClearBits(events, LINK_DONE | LINK_STOP_FAILED);
    esp_ble_gattc_cancel_open_params_t params = { .gattc_if = atomic_load(&gatt_if) };
    portENTER_CRITICAL(&link_lock);
    link_state_t previous = link.state;
    memcpy(params.remote_bda, link.address, sizeof(params.remote_bda));
    if (previous == OPENING) link.state = CANCELLING;
    if (previous == LINKED) link.state = CLOSING;
    portEXIT_CRITICAL(&link_lock);
    if (previous == IDLE) return ESP_OK;
    esp_err_t err = ESP_OK;
    if (previous == OPENING) err = esp_ble_gattc_cancel_open(&params);
    if (previous == LINKED) err = esp_ble_gap_disconnect(params.remote_bda);
    if (err != ESP_OK) {
        stop_failed(params.remote_bda, previous);
        return err;
    }
    EventBits_t bits = xEventGroupWaitBits(events, LINK_DONE | LINK_STOP_FAILED, pdTRUE,
                                           pdFALSE, pdMS_TO_TICKS(5000));
    if (bits & LINK_DONE) return ESP_OK;
    return (bits & LINK_STOP_FAILED) ? ESP_FAIL : ESP_ERR_TIMEOUT;
}

#else

void pxa_bt_peer_ble_event(esp_gap_ble_cb_event_t event, esp_ble_gap_cb_param_t *param)
{
    (void)event;
    (void)param;
}

static esp_err_t set_ble_visible(bool visible) { return visible ? ESP_ERR_NOT_SUPPORTED : ESP_OK; }

esp_err_t pxa_bt_radio_connect(const uint8_t address[6], uint8_t addr_type, bool background)
{
    (void)background;
    (void)address;
    (void)addr_type;
    return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t pxa_bt_radio_disconnect(void) { return ESP_ERR_NOT_SUPPORTED; }

#endif

uint8_t pxa_bt_radio_link_capabilities(void)
{
#if BLE_PEER
    return PXA_BT_RADIO_BLE;
#else
    return 0;
#endif
}

uint8_t pxa_bt_radio_visibility_capabilities(void)
{
    return PXA_BT_RADIO_CLASSIC | pxa_bt_radio_link_capabilities();
}

esp_err_t pxa_bt_radio_set_visible(uint8_t transports)
{
    if (transports & ~pxa_bt_radio_visibility_capabilities()) return ESP_ERR_NOT_SUPPORTED;
    if ((!events || timed_out || !local_name[0]) && transports) return ESP_ERR_INVALID_STATE;
    esp_err_t err = set_classic_visible((transports & PXA_BT_RADIO_CLASSIC) != 0);
    if (err != ESP_OK && transports) return err;
    esp_err_t ble = set_ble_visible((transports & PXA_BT_RADIO_BLE) != 0);
    if (ble != ESP_OK && transports) (void)set_classic_visible(false);
    return err == ESP_OK ? ble : err;
}

esp_err_t pxa_bt_radio_set_name(const char *name)
{
    size_t len = name ? strnlen(name, sizeof(local_name)) : 0;
    if (!pxsys_display_text_validate(pxsys_string(name, len), sizeof(local_name) - 1))
        return ESP_ERR_INVALID_ARG;
    if (!events || timed_out) return ESP_ERR_INVALID_STATE;
    if (strcmp(local_name, name) == 0) return ESP_OK;
    /* Service serializes rename with visibility transitions. */
    if (classic_visible) return ESP_ERR_INVALID_STATE;
#if BLE_PEER
    if (atomic_load(&advertising)) return ESP_ERR_INVALID_STATE;
#endif
    esp_err_t err = esp_bt_gap_set_device_name(name);
    if (err == ESP_OK) err = esp_ble_gap_set_device_name(name);
    if (err == ESP_OK) memcpy(local_name, name, len + 1);
    return err;
}

esp_err_t pxa_bt_peer_stop(void)
{
    esp_err_t err = pxa_bt_radio_set_visible(0);
#if BLE_PEER
    esp_err_t closed = pxa_bt_radio_disconnect();
    if (err == ESP_OK) err = closed;
#endif
    return err;
}

void pxa_bt_peer_reset(EventGroupHandle_t group)
{
    /* Called with the host stopped and callbacks drained. */
    events = group;
    timed_out = 0;
    atomic_store(&failed, 0);
    local_name[0] = 0;
    classic_visible = false;
#if BLE_PEER
    atomic_store(&gatt_if, ESP_GATT_IF_NONE);
    atomic_store(&accepting, false);
    atomic_store(&advertising, false);
    link.state = IDLE;
#if CONFIG_BT_BLE_SMP_ENABLE
    hid_peer.outgoing = false;
    pxa_hogp_reset();
#endif
#endif
}

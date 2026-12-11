#include "radio_p4_hci.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nimble/hci_common.h"
#include "nimble/transport.h"
#include "os/os_mbuf.h"

enum { H4_ACL_PACKET = 0x02, H4_EVENT_PACKET = 0x04 };

static portMUX_TYPE rx_lock = portMUX_INITIALIZER_UNLOCKED;
static p4_wireless_hci_rx_cb_t nimble_rx;
static unsigned rx_in_flight;
static esp_err_t open_result = ESP_ERR_INVALID_STATE;

static void receive(uint8_t type, uint8_t *data, uint16_t length)
{
    if (!data) return;
    if (type == H4_EVENT_PACKET) {
        /* The supplier callback reads the LE Meta subevent byte. */
        if (length < 2 || length != 2u + data[1] ||
            (data[0] == BLE_HCI_EVCODE_LE_META && length < 3)) return;
    } else if (type == H4_ACL_PACKET) {
        if (length < 4 || length != 4u + data[2] + ((unsigned)data[3] << 8)) return;
    } else {
        return;
    }

    portENTER_CRITICAL(&rx_lock);
    p4_wireless_hci_rx_cb_t callback = nimble_rx;
    if (callback) ++rx_in_flight;
    portEXIT_CRITICAL(&rx_lock);
    if (!callback) return;

    callback(type, data, length);
    portENTER_CRITICAL(&rx_lock);
    --rx_in_flight;
    portEXIT_CRITICAL(&rx_lock);
}

esp_err_t __real_p4_wireless_hci_open(p4_wireless_hci_rx_cb_t callback);
esp_err_t __wrap_p4_wireless_hci_open(p4_wireless_hci_rx_cb_t callback)
{
    portENTER_CRITICAL(&rx_lock);
    nimble_rx = callback;
    portEXIT_CRITICAL(&rx_lock);
    open_result = __real_p4_wireless_hci_open(receive);
    return open_result;
}

esp_err_t pxa_bt_p4_hci_status(void)
{
    return open_result;
}

void ble_transport_ll_deinit(void)
{
    /* The shared radio driver has no unregister API. Drain its current
     * callback before NimBLE destroys its queues and memory pools. */
    portENTER_CRITICAL(&rx_lock);
    nimble_rx = NULL;
    while (rx_in_flight) {
        portEXIT_CRITICAL(&rx_lock);
        vTaskDelay(1);
        portENTER_CRITICAL(&rx_lock);
    }
    portEXIT_CRITICAL(&rx_lock);
    open_result = ESP_ERR_INVALID_STATE;
}

#if !MYNEWT_VAL(BLE_ROLE_CENTRAL) && !MYNEWT_VAL(BLE_ROLE_PERIPHERAL)
/* The supplier shim references the ACL entry point even in observer builds.
 * NimBLE omits its ACL implementation when all connection roles are off. */
int ble_transport_to_hs_acl_impl(struct os_mbuf *packet)
{
    os_mbuf_free_chain(packet);
    return 0;
}
#endif

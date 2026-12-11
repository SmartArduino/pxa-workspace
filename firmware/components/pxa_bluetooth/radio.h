#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "pxsys/bluetooth.h"

enum {
    PXA_BT_RADIO_BLE = 1,
    PXA_BT_RADIO_CLASSIC = 2,
};

/* The service serializes calls on a worker, outside callback/GUI locks. */
uint8_t pxa_bt_radio_capabilities(void);
uint8_t pxa_bt_radio_visibility_capabilities(void);
uint8_t pxa_bt_radio_link_capabilities(void);
/* Apply a validated UTF-8 name while hidden. Persistence and the bounded
 * discoverable window belong to the service. Hiding stops new connections and
 * leaves an established link alone; power-off releases it. */
esp_err_t pxa_bt_radio_set_name(const char *name);
esp_err_t pxa_bt_radio_set_visible(uint8_t transports);
/* An accepted direct open may still fail. The controller supplies the final
 * link event. disconnect() cancels either a pending open or an established link. */
esp_err_t pxa_bt_radio_connect(const uint8_t address[6], uint8_t addr_type, bool background);
esp_err_t pxa_bt_radio_disconnect(void);
bool pxa_bt_radio_is_on(void);
esp_err_t pxa_bt_radio_power(bool enabled);
esp_err_t pxa_bt_radio_scan(uint8_t transport, uint8_t seconds, uint32_t token);
esp_err_t pxa_bt_radio_cancel(void);

/* Callbacks may run before scan() returns. Address bytes are in display order.
 * Address and name are borrowed only for this call; name need not be terminated. */
void pxa_bt_radio_result(uint32_t token, uint8_t transport, const uint8_t address[6],
                         uint8_t addr_type, int8_t rssi, const uint8_t *name, size_t name_len,
                         bool connectable);
void pxa_bt_radio_scan_done(uint32_t token, esp_err_t status);

/* Physical BLE link events. No pairing, bonding or profile is implied.
 * A failed outgoing attempt reports connected=false and its error. */
void pxa_bt_radio_link_changed(const uint8_t address[6], uint8_t addr_type,
                               bool connected, esp_err_t status);
void pxa_bt_radio_input_changed(pxsys_bt_input_state_t state);
void pxa_bt_radio_remember_gamepad(const uint8_t address[6], uint8_t type);

/* BLE advertising and classic EIR both use length/type/value elements. */
static inline const uint8_t *pxa_bt_radio_name(const uint8_t *data, size_t len, size_t *name_len)
{
    const uint8_t *name = NULL;
    *name_len = 0;
    while (len > 1) {
        size_t field = data[0];
        if (field == 0 || field >= len) break;
        if (field > 1 && (data[1] == 0x08 || data[1] == 0x09)) {
            name = data + 2;
            *name_len = field - 1;
            if (data[1] == 0x09) break;
        }
        data += field + 1;
        len -= field + 1;
    }
    return name;
}

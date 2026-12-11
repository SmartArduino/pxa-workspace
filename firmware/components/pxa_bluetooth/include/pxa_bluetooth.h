#ifndef PXA_ESP_BLUETOOTH_PROVIDER_H
#define PXA_ESP_BLUETOOTH_PROVIDER_H

#include <stdbool.h>
#include "sdkconfig.h"
#include "pxsys/bluetooth.h"
#include "pxsys/system_status.h"

#ifdef __cplusplus
extern "C" {
#endif

#if (CONFIG_IDF_TARGET_ESP32S31 && CONFIG_BT_BLUEDROID_ENABLED && CONFIG_BT_CLASSIC_ENABLED && \
     CONFIG_BT_CTRL_BREDR_ENABLE && CONFIG_BT_CTRL_BLE_ENABLE && CONFIG_BT_BLE_42_SCAN_EN) || \
    (CONFIG_IDF_TARGET_ESP32S3 && CONFIG_BT_CONTROLLER_ENABLED && CONFIG_BT_NIMBLE_ENABLED && CONFIG_BT_NIMBLE_ROLE_OBSERVER) || \
    (CONFIG_IDF_TARGET_ESP32P4 && CONFIG_P4_WIRELESS && CONFIG_BT_CONTROLLER_DISABLED && \
     CONFIG_BT_NIMBLE_ENABLED && CONFIG_BT_NIMBLE_ROLE_OBSERVER && !CONFIG_BT_NIMBLE_TRANSPORT_UART)
#define PXA_BLUETOOTH_AVAILABLE 1
/* The provider is process-wide. Only explicit power requests initialize the radio. */
const pxsys_bt_provider_t* pxa_bluetooth_provider(void);
pxsys_status_t pxa_bluetooth_set_toggle(void* context, pxsys_toggle_control_t control,
                                        uint8_t enabled);
void pxa_bluetooth_update_status(pxsys_system_status_snapshot_t* snapshot);
void pxa_bluetooth_restore(void);
void pxa_bluetooth_poll(void);
void pxa_bluetooth_suspend(void);
typedef struct {
    uint32_t buttons, stick_buttons;
    int16_t axes[4];
    uint8_t sticks;
} pxa_bt_gamepad_input_t;
/* Single consumer. Returns true when an input transition was read. Otherwise
 * outputs the current state for a foreground app that has just subscribed. */
bool pxa_bluetooth_gamepad_state(pxa_bt_gamepad_input_t *input, bool *connected);
#else
#define PXA_BLUETOOTH_AVAILABLE 0
#endif

#if PXA_BLUETOOTH_AVAILABLE && CONFIG_PXA_ENABLE_PERMISSIONS
#define PXA_GUEST_BLUETOOTH 1
#else
#define PXA_GUEST_BLUETOOTH 0
#endif

#ifdef __cplusplus
}
#endif
#endif

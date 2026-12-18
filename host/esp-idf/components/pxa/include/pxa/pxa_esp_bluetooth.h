#ifndef PXA_ESP_BLUETOOTH_BACKEND_H
#define PXA_ESP_BLUETOOTH_BACKEND_H

#include "pxa/bluetooth.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Bind during product initialization, before starting the guest runtime.
 * The backend and its provider must outlive all app activations. */
void pxa_esp_bluetooth_set_backend(const pxa_bluetooth_backend_t *backend);
const pxa_bluetooth_backend_t *pxa_esp_bluetooth_backend(void);

#ifdef __cplusplus
}
#endif
#endif

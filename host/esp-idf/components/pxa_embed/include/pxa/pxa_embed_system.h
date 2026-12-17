// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "pxsys/esp_pxa_bridge.h"
#ifdef __cplusplus
extern "C" {
#endif
/* For products that construct their own standard system. Called on the
 * UI owner before the runtime starts. The caller owns the system. */
pxsys_status_t pxa_embed_attach_system(const pxsys_esp_pxa_bridge_config_t *config,
                                        pxsys_esp_pxa_bridge_t **output);
pxsys_status_t pxa_embed_detach_system(pxsys_esp_pxa_bridge_t *bridge);
#ifdef __cplusplus
}
#endif

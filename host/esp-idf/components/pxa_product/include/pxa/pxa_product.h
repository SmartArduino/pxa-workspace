// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "pxa_integration.h"
#include "pxa_board_api.h"

#ifdef __cplusplus
extern "C" {
#endif
/* The board descriptor must remain valid throughout the boot. */
bool pxa_product_start(const pxa_product_profile_t *profile, const pxa_board_port_t *board);
#ifdef __cplusplus
}
#endif

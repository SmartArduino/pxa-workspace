// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "pxa/pxa_board_port.h"

#ifdef __cplusplus
extern "C" {
#endif
bool pxa_product_bind_board(const pxa_board_port_t* board);
const pxa_board_port_t* pxa_product_board(void);
void pxa_product_attach_display(pxsys_standard_system_t* system);
#ifdef __cplusplus
}
#endif

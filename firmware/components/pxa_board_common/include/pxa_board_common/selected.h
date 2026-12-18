// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <pxa/pxa_board_port.h>

#ifdef __cplusplus
extern "C" {
#endif
/* The selected board exports one immutable descriptor for the whole boot. */
const pxa_board_port_t* pxa_board_selected(void);
#ifdef __cplusplus
}
#endif

// SPDX-License-Identifier: Apache-2.0
#include "pxa/pxa_product.h"

bool pxa_product_start(const pxa_product_profile_t *profile, const pxa_board_port_t *board) {
    return profile && profile->struct_size == sizeof(*profile) &&
           pxa_board_register(board) && pxa_integration_start(profile);
}

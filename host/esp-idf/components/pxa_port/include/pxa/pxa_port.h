// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <stdbool.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint32_t native_width, native_height;
    uint8_t rotation, supported_rotations;
} pxa_port_display_t;

/* Bind once before starting the Host. The SDK copies this descriptor. The
 * context and callbacks remain product-owned for the lifetime of the Host.
 * A fixed display only needs width and height. A dynamic display supplies
 * both callbacks. Display queries must be safe on the runtime thread. */
typedef struct {
    uint32_t struct_size;
    void *context;
    uint32_t width, height;
    bool (*get_display)(void *context, pxa_port_display_t *output);
    bool (*set_orientation)(void *context, uint8_t preference);
    void (*prepare_catalog_storage)(void *context);
} pxa_port_t;

bool pxa_port_register(const pxa_port_t *port);
bool pxa_port_get_display(pxa_port_display_t *output);
bool pxa_port_set_orientation(uint8_t preference);
void pxa_port_prepare_catalog_storage(void);
#ifdef __cplusplus
}
#endif

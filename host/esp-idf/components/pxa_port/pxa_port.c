// SPDX-License-Identifier: Apache-2.0
#include "pxa/pxa_port.h"
#include "pxa/display_rotation.h"

static pxa_port_t active;

bool pxa_port_register(const pxa_port_t *port) {
    if (!port || port->struct_size != sizeof(*port) ||
        (!!port->get_display != !!port->set_orientation) ||
        (!port->get_display && (!port->width || !port->height)))
        return false;
    if (active.struct_size)
        return active.context == port->context && active.width == port->width &&
               active.height == port->height && active.get_display == port->get_display &&
               active.set_orientation == port->set_orientation &&
               active.prepare_catalog_storage == port->prepare_catalog_storage;
    active = *port;
    return true;
}

bool pxa_port_get_display(pxa_port_display_t *output) {
    if (!output || !active.struct_size) return false;
    if (active.get_display) return active.get_display(active.context, output);
    *output = (pxa_port_display_t){ active.width, active.height, 0, 1 };
    return true;
}

bool pxa_port_set_orientation(uint8_t preference) {
    if (active.set_orientation) return active.set_orientation(active.context, preference);
    uint8_t rotation;
    return pxa_display_resolve_rotation(active.width, active.height, 0, 0,
                                        preference, 1, &rotation);
}

void pxa_port_prepare_catalog_storage(void) {
    if (active.prepare_catalog_storage) active.prepare_catalog_storage(active.context);
}

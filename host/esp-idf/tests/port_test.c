// SPDX-License-Identifier: Apache-2.0
#include "pxa/pxa_port.h"
#include "pxa/display_rotation.h"
#include <assert.h>

static unsigned calls;
static bool get_display(void *context, pxa_port_display_t *out) {
    assert(context == &calls);
    *out = (pxa_port_display_t){240, 320, 1, 3};
    return true;
}
static bool set_orientation(void *context, uint8_t orientation) {
    assert(context == &calls);
    return orientation == PXA_ORIENTATION_LANDSCAPE;
}
static void prepare(void *context) { assert(context == &calls); ++calls; }

int main(int argc, char **argv) {
    (void)argv;
    pxa_port_display_t display;
    pxa_port_t port = {.struct_size = sizeof(port), .context = &calls};
    assert(!pxa_port_get_display(&display));
    assert(!pxa_port_register(NULL) && !pxa_port_register(&port));
    port.get_display = get_display;
    assert(!pxa_port_register(&port));
    port.prepare_catalog_storage = prepare;
    if (argc > 1) {
        port.set_orientation = set_orientation;
    } else {
        port.get_display = NULL;
        port.width = 320;
        port.height = 240;
    }
    assert(pxa_port_register(&port) && pxa_port_register(&port));
    port.context = NULL;
    assert(!pxa_port_register(&port));
    assert(pxa_port_get_display(&display));
    assert(display.native_width == (argc > 1 ? 240u : 320u));
    assert(display.rotation == (argc > 1 ? 1 : 0));
    assert(pxa_port_set_orientation(PXA_ORIENTATION_LANDSCAPE));
    assert(!pxa_port_set_orientation(PXA_ORIENTATION_PORTRAIT));
    assert(!calls);
    pxa_port_prepare_catalog_storage();
    assert(calls == 1);
    return 0;
}

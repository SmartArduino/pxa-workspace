// SPDX-License-Identifier: Apache-2.0
#ifndef PXA_EXT_PERIPHERALS_H
#define PXA_EXT_PERIPHERALS_H
#include <pxa/permission.h>
#include <pxa/assets.h>
#include <stddef.h>
#include <string.h>
#include "peripherals_protocol.h"
#ifdef __cplusplus
extern "C" {
#endif
typedef struct {
    uint16_t id, kind;
    uint32_t flags;
    char name[PXA_PERIPHERALS_NAME_BYTES];
} pxa_peripheral_port_t;
typedef struct {
    uint32_t generation, flags; /* present=1, valid=2, claimed=4, unknown=8, error=16 */
    uint16_t board_type, board_id, hardware_version, vendor_id;
    uint32_t serial_number;
    char name[32];
} pxa_peripheral_module_t;
typedef struct {
    uint32_t id;
    uint16_t encoding, width, height, quality;
    uint32_t max_frame_bytes, period_us, flags;
} pxa_camera_profile_t;
typedef struct {
    uint32_t struct_size;
    void *context;
    pxa_status_t (*list)(void *, pxa_peripheral_port_t *, size_t capacity, size_t *count);
    pxa_status_t (*module)(void *, uint16_t port, pxa_peripheral_module_t *);
    /* Any non-NULL device returned by open is owned by the Host, including
     * partial creation on error; the Host calls close to roll it back. */
    pxa_status_t (*open)(void *, uint64_t owner, uint16_t port, uint16_t mode,
        uint32_t parameter, uint16_t address, void **device);
    int32_t (*io)(void *, void *device, uint32_t operation, uint8_t *, size_t);
    /* start copies input before returning; poll never performs device I/O.
     * Cookies distinguish queued work even after a resource slot is reused. */
    pxa_status_t (*start)(void *, void *device, uint64_t cookie,
        const uint8_t *, uint16_t tx_size, uint16_t rx_size);
    /* On success bytes must equal the accepted rx_size, including zero for write-only I/O. */
    pxa_status_t (*poll)(void *, void *device, uint64_t cookie, uint8_t *, size_t *bytes);
    void (*cancel)(void *, void *device, uint64_t cookie);
    /* Nonblocking: retain native resources until any worker finishes. */
    void (*close)(void *, void *device);
    /* Optional asynchronous initialization. open only reserves/queues a device;
     * ready returns WOULD_BLOCK until prepared, OK or a known error. It must
     * never do device I/O. close cancels preparation and retains native state
     * until the worker has finished. Omit for synchronous backends. */
    pxa_status_t (*ready)(void *, void *device);
    /* Cached capabilities only. IDs are stable, board-owned OPEN parameters.
     * Zero selects the default. Unknown IDs fail without native side effects. */
    pxa_status_t (*camera_profiles)(void *, uint16_t port, pxa_camera_profile_t *,
                                   size_t capacity, size_t *count);
    /* Nonblocking, optional. Transfers one immutable, budgeted IMAGE reference
     * on OK. WOULD_BLOCK queues native work. close cancels any queued result. */
    pxa_status_t (*camera_preview)(void *, void *device, pxa_raster_asset_t **);
    /* Optional maximum native io(READ) span for a validated frame payload.
     * Zero keeps the 256-byte backend contract. Raw port I/O always keeps it. */
    uint32_t camera_read_bytes;
} pxa_peripherals_backend_t;
#define PXA_PERIPHERALS_BACKEND_BASE_SIZE offsetof(pxa_peripherals_backend_t, ready)
#define PXA_PERIPHERALS_BACKEND_READY_SIZE offsetof(pxa_peripherals_backend_t, camera_profiles)
#define PXA_PERIPHERALS_BACKEND_PROFILES_SIZE offsetof(pxa_peripherals_backend_t, camera_preview)
#define PXA_PERIPHERALS_BACKEND_PREVIEW_SIZE offsetof(pxa_peripherals_backend_t, camera_read_bytes)
#define PXA_CAMERA_READ_WINDOW (64u * PXA_PERIPHERALS_MAX_TRANSFER)
/* Call after validating BASE_SIZE. Older registrations may end at any
 * optional member boundary. Copy only complete function pointers. */
static inline void pxa_peripherals_copy_backend(pxa_peripherals_backend_t *out,
                                                const pxa_peripherals_backend_t *source) {
    const size_t size = source->struct_size;
    const size_t bytes = size >= sizeof(*out) ? sizeof(*out) :
        size >= PXA_PERIPHERALS_BACKEND_PREVIEW_SIZE ? PXA_PERIPHERALS_BACKEND_PREVIEW_SIZE :
        size >= PXA_PERIPHERALS_BACKEND_PROFILES_SIZE ? PXA_PERIPHERALS_BACKEND_PROFILES_SIZE :
        size >= PXA_PERIPHERALS_BACKEND_READY_SIZE ? PXA_PERIPHERALS_BACKEND_READY_SIZE :
        PXA_PERIPHERALS_BACKEND_BASE_SIZE;
    memset(out, 0, sizeof(*out));
    memcpy(out, source, bytes);
    out->struct_size = (uint32_t)bytes;
}
typedef struct pxa_peripherals_service pxa_peripherals_service_t;
size_t pxa_peripherals_service_workspace_size(void);
pxa_status_t pxa_peripherals_service_init(void *, size_t, pxa_runtime_t *,
    pxa_permission_service_t *, const pxa_peripherals_backend_t *, pxa_peripherals_service_t **);
pxa_status_t pxa_peripherals_service_register(pxa_peripherals_service_t *);
void pxa_peripherals_service_set_assets(pxa_peripherals_service_t *, pxa_assets_service_t *);
void pxa_peripherals_service_set_foreground(pxa_peripherals_service_t *, pxa_component_t);
int pxa_peripherals_service_pending(const pxa_peripherals_service_t *);
void pxa_peripherals_service_poll(pxa_peripherals_service_t *);
#ifdef __cplusplus
}
#endif
#endif

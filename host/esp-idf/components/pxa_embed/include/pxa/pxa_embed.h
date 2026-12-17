// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "lvgl.h"
#include "pxa/pxa_host.h"
#include "pxa/pxa_port.h"
#include "pxsys/standard_system.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Configuration is copied. All borrowed resources must outlive the Host.
 * select_file opens the product picker. Submit the selected absolute path
 * with pxa_apps_install_file() from the UI thread, even for async pickers. */
typedef struct {
    uint32_t struct_size;
    const pxa_port_t *port;
    pxsys_standard_system_t *system;  /* Optional, without an attached PXA bridge. */
    void *context;
    void (*select_file)(void *context);
    void (*app_visible)(void *context, bool visible);
} pxa_embed_config_t;
#define PXA_EMBED_CONFIG_INIT() { sizeof(pxa_embed_config_t), NULL, NULL, NULL, NULL, NULL }

/* Register the product's already mounted CONFIG_PXA_MOUNT_POINT volume.
 * Never mounts, formats, or scans used blocks. Call once before startup. */
pxa_status_t pxa_embed_register_littlefs(void);

/* Start once after the default display, UI dispatcher, NVS and volumes are
 * ready. Call with no display lock held. Other APIs run on the LVGL owner. */
pxa_status_t pxa_embed_start(const pxa_embed_config_t *config);
/* UI owner only. Each reason is idempotent, and clearing one does not
 * override another. Keep the LVGL loop running to deliver lifecycle events.
 * Use pxa_host_prepare_shutdown(timeout_ms) off the UI and runtime tasks
 * before cutting power. A borrowed System keeps its own renderer policy. */
typedef enum {
    PXA_EMBED_COVERED = 1,
    PXA_EMBED_PAGE_HIDDEN = 2,
    PXA_EMBED_SLEEPING = 4
} pxa_embed_suspend_reason_t;
pxa_status_t pxa_embed_set_suspended(pxa_embed_suspend_reason_t reason, bool suspended);
pxa_status_t pxa_embed_manager_mount(lv_obj_t *parent);
bool pxa_embed_can_select_file(void);
void pxa_embed_select_file(void);
bool pxa_embed_back(void);

typedef uint32_t pxa_operation_id_t;
typedef enum {
    PXA_APPS_CATALOG, PXA_APPS_RUNTIME, PXA_APPS_COMPLETED
} pxa_apps_event_type_t;
typedef struct {
    pxa_apps_event_type_t type;
    pxa_operation_id_t operation;
    pxa_status_t status;
} pxa_apps_event_t;
typedef void (*pxa_apps_listener_t)(void *context, const pxa_apps_event_t *event);
pxa_status_t pxa_apps_subscribe(pxa_apps_listener_t listener, void *context, uint32_t *token);
void pxa_apps_unsubscribe(uint32_t token);

/* A page of copied records. total includes entries outside the requested page.
 * WOULD_BLOCK means discovery or a store update is in progress. Subscribed
 * clients can retry on PXA_APPS_CATALOG. Never act on row positions. */
pxa_status_t pxa_apps_query(size_t offset, pxa_host_package_info_t *rows, size_t capacity,
                            size_t *count, size_t *total);
/* Use expected_version == 0 for the first page. Supply the returned version
 * to continue reading the same ordered catalog. BAD_STATE with a nonzero
 * version means the catalog changed and count/total are zero; start again. */
pxa_status_t pxa_apps_query_versioned(size_t offset, pxa_host_package_info_t *rows,
    size_t capacity, size_t *count, size_t *total, uint64_t expected_version,
    uint64_t *version);
pxa_status_t pxa_apps_launch(const char *identity, pxa_operation_id_t *id);
pxa_status_t pxa_apps_stop(const char *identity, pxa_operation_id_t *id);
/* Uninstall stops an existing task normally before submitting storage work.
 * The same operation ID reports the outcome of both steps. */
pxa_status_t pxa_apps_manage(const char *identity, pxa_host_app_action_t action,
                             pxa_operation_id_t *id);
pxa_status_t pxa_apps_install_file(const char *path, pxa_operation_id_t *id);
pxa_status_t pxa_apps_set_permission(const char *identity, size_t index, bool granted,
                                     pxa_operation_id_t *id);
/* Returns WOULD_BLOCK while pending or NOT_FOUND for an evicted result.
 * On OK the final operation status is returned in result. */
pxa_status_t pxa_operation_get(pxa_operation_id_t id, pxa_status_t *result);
#ifdef __cplusplus
}
#endif

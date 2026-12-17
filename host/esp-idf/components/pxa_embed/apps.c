// SPDX-License-Identifier: Apache-2.0
#include "internal.h"
#include <string.h>

/* All fields are confined to the LVGL owner. The runtime only posts a result
 * under lv_lock(). Never keep page pointers in runtime jobs or catalog rows. */
typedef struct {
    pxa_apps_listener_t callback;
    void *context;
    uint32_t token;
} listener_t;

typedef enum { LAUNCH, STOP, MUTATE } operation_kind_t;
typedef struct { uint32_t id; pxa_status_t status; } result_t;
static pxsys_standard_system_t *system_instance;
static listener_t listeners[8];
static result_t history[8];
static uint32_t next_token, next_id;
static size_t cursor;
static struct {
    operation_kind_t kind;
    pxsys_instance_ref_t instance;
    result_t result;
    lv_timer_t *timer;
    bool ready;
} pending;

static uint32_t serial(uint32_t *value) {
    if (++*value == 0) ++*value;
    return *value;
}

static void emit(pxa_apps_event_type_t type, uint32_t id, pxa_status_t status) {
    const pxa_apps_event_t event = {type, id, status};
    uint32_t tokens[8];
    for (size_t i = 0; i < 8; ++i) tokens[i] = listeners[i].token;
    for (size_t i = 0; i < 8; ++i) {
        if (tokens[i] && listeners[i].token == tokens[i])
            listeners[i].callback(listeners[i].context, &event);
    }
}

pxa_status_t pxa_apps_subscribe(pxa_apps_listener_t listener, void *context, uint32_t *token) {
    if (!listener || !token) return PXA_STATUS_INVALID_ARGUMENT;
    if (!system_instance) return PXA_STATUS_BAD_STATE;
    for (size_t i = 0; i < 8; ++i) {
        if (listeners[i].token) continue;
        *token = serial(&next_token);
        listeners[i] = (listener_t){listener, context, *token};
        return PXA_STATUS_OK;
    }
    return PXA_STATUS_RESOURCE_LIMIT;
}

void pxa_apps_unsubscribe(uint32_t token) {
    for (size_t i = 0; i < 8; ++i)
        if (listeners[i].token == token) listeners[i] = (listener_t){0};
}

typedef struct {
    size_t offset, capacity, count, total;
    pxa_host_package_info_t *rows;
    const char *identity;
} query_t;

static void collect(void *context, const pxa_host_package_info_t *row) {
    query_t *q = context;
    if (q->total++ < q->offset || q->count == q->capacity) return;
    if (!q->identity || !strcmp(q->identity, row->id)) q->rows[q->count++] = *row;
}

pxa_status_t pxa_apps_query(size_t offset, pxa_host_package_info_t *rows, size_t capacity,
                            size_t *count, size_t *total) {
    if (!count || !total || (!rows && capacity)) return PXA_STATUS_INVALID_ARGUMENT;
    *count = *total = 0;
    pxa_status_t status = pxa_host_package_catalog_status();
    if (status != PXA_STATUS_OK) return status;
    if (!capacity) {
        *total = pxa_host_package_count();
        return PXA_STATUS_OK;
    }
    query_t q = {.offset = offset, .capacity = capacity, .rows = rows};
    pxa_host_visit_packages(false, SIZE_MAX, collect, &q);
    *count = q.count;
    *total = q.total;
    return PXA_STATUS_OK;
}

static pxa_status_t lookup(const char *identity, pxa_host_package_info_t *row) {
    if (!identity || !*identity) return PXA_STATUS_INVALID_ARGUMENT;
    pxa_status_t status = pxa_host_package_catalog_status();
    if (status != PXA_STATUS_OK) return status;
    query_t q = {.capacity = 1, .rows = row, .identity = identity};
    pxa_host_visit_packages(false, SIZE_MAX, collect, &q);
    if (!q.count) return PXA_STATUS_NOT_FOUND;
    if (!row->has_publisher_root || row->ambiguous) return PXA_STATUS_DENIED;
    return PXA_STATUS_OK;
}

static void discard(void) {
    if (pending.timer) lv_timer_delete(pending.timer);
    memset(&pending, 0, sizeof(pending));
}

void pxa_apps_bind(pxsys_standard_system_t *system) {
    system_instance = system;
    if (!system) {
        discard();
        memset(listeners, 0, sizeof(listeners));
    }
}

void pxa_apps_catalog_changed(void) {
    emit(PXA_APPS_CATALOG, 0, pxa_host_package_catalog_status());
}

static void deliver(lv_timer_t *timer) {
    (void)timer;
    result_t result = pending.result;
    if (!pending.ready) result.status = PXA_STATUS_TIMED_OUT;
    discard();
    history[cursor++ % 8] = result;
    emit(PXA_APPS_COMPLETED, result.id, result.status);
}

static void complete(pxa_status_t status) {
    if (!pending.timer || pending.ready) return;
    pending.ready = true;
    pending.result.status = status;
    lv_timer_resume(pending.timer);
    lv_timer_ready(pending.timer);
}

static void runtime_completed(void *context, pxa_status_t result) {
    lv_lock();
    if (pending.result.id == (uint32_t)(uintptr_t)context) complete(result);
    lv_unlock();
}

void pxa_apps_task_changed(pxsys_instance_ref_t instance, bool foreground) {
    if (pending.timer && pending.kind != MUTATE && pending.instance.slot == instance.slot &&
        pending.instance.generation == instance.generation) {
        if (pending.kind == LAUNCH) complete(foreground ? PXA_STATUS_OK : PXA_STATUS_UNAVAILABLE);
        else if (!foreground) complete(PXA_STATUS_OK);
    }
    emit(PXA_APPS_RUNTIME, 0, PXA_STATUS_OK);
}

static pxa_status_t begin(operation_kind_t kind, pxa_operation_id_t *output) {
    if (!output) return PXA_STATUS_INVALID_ARGUMENT;
    *output = 0;
    if (!system_instance) return PXA_STATUS_BAD_STATE;
    if (pending.timer) return PXA_STATUS_BUSY;
    pending.timer = lv_timer_create(deliver, 30000, NULL);
    if (!pending.timer) return PXA_STATUS_RESOURCE_LIMIT;
    /* User confirmation and storage I/O have no artificial deadline. */
    if (kind == MUTATE) lv_timer_pause(pending.timer);
    pending.kind = kind;
    pending.instance = pxsys_instance_ref_invalid();
    pending.result.id = serial(&next_id);
    return PXA_STATUS_OK;
}

static pxa_status_t submitted(pxa_status_t status, pxa_operation_id_t *output) {
    if (status == PXA_STATUS_OK) *output = pending.result.id;
    else discard();
    return status;
}

pxa_status_t pxa_operation_get(pxa_operation_id_t id, pxa_status_t *result) {
    if (!id || !result) return PXA_STATUS_INVALID_ARGUMENT;
    if (pending.result.id == id) return PXA_STATUS_WOULD_BLOCK;
    for (size_t i = 0; i < 8; ++i) {
        if (history[i].id != id) continue;
        *result = history[i].status;
        return PXA_STATUS_OK;
    }
    return PXA_STATUS_NOT_FOUND;
}

static pxa_status_t task_submitted(pxsys_status_t status, pxa_operation_id_t *id) {
    switch (status) {
    case PXSYS_STATUS_OK: complete(PXA_STATUS_OK); break;
    case PXSYS_STATUS_PENDING: break;
    case PXSYS_STATUS_NOT_FOUND: return submitted(PXA_STATUS_NOT_FOUND, id);
    case PXSYS_STATUS_DENIED: return submitted(PXA_STATUS_DENIED, id);
    case PXSYS_STATUS_BUSY: return submitted(PXA_STATUS_BUSY, id);
    case PXSYS_STATUS_RESOURCE_LIMIT:
    case PXSYS_STATUS_NO_MEMORY: return submitted(PXA_STATUS_RESOURCE_LIMIT, id);
    default: return submitted(PXA_STATUS_UNAVAILABLE, id);
    }
    return submitted(PXA_STATUS_OK, id);
}

pxa_status_t pxa_apps_launch(const char *identity, pxa_operation_id_t *id) {
    pxa_host_package_info_t row;
    pxa_status_t status = begin(LAUNCH, id);
    if (status) return status;
    status = lookup(identity, &row);
    if (status) return submitted(status, id);
    if (!row.installed || !row.enabled) return submitted(PXA_STATUS_DENIED, id);
    pxsys_app_identity_t app = {.app_id = pxsys_string_from_cstr(row.app_id)};
    memcpy(app.publisher_root, row.publisher_root, sizeof(app.publisher_root));
    pxsys_task_manager_t *tasks = pxsys_standard_system_tasks(system_instance);
    pxsys_status_t rc = pxsys_task_manager_resume_app(tasks, &app);
    if (rc == PXSYS_STATUS_NOT_FOUND) {
        pxsys_intent_t intent = {.struct_size = sizeof(intent),
            .action = pxsys_string_from_cstr("system.intent.main"), .target = &app};
        rc = pxsys_task_manager_start(tasks, &intent, &pending.instance);
    } else if (rc == PXSYS_STATUS_OK || rc == PXSYS_STATUS_PENDING) {
        /* A retry may find a still-starting Guest. Foregrounding that task
         * records intent, but only a matching lifecycle event proves success. */
        for (size_t i = 0; i < pxsys_task_manager_count(tasks); ++i) {
            pxsys_instance_snapshot_t snapshot = {.struct_size = sizeof(snapshot)};
            pxsys_instance_ref_t ref;
            if (pxsys_task_manager_task(tasks, i, &ref, &snapshot) != PXSYS_STATUS_OK ||
                !snapshot.app || !pxsys_app_identity_equal(&app, &snapshot.app->identity)) continue;
            pending.instance = ref;
            if (snapshot.lifecycle.state == PXSYS_APP_STARTING) rc = PXSYS_STATUS_PENDING;
            break;
        }
    }
    return task_submitted(rc, id);
}

pxa_status_t pxa_apps_stop(const char *identity, pxa_operation_id_t *id) {
    pxa_host_package_info_t row;
    pxa_status_t status = begin(STOP, id);
    if (status) return status;
    status = lookup(identity, &row);
    if (status) return submitted(status, id);
    pxsys_task_manager_t *tasks = pxsys_standard_system_tasks(system_instance);
    pxsys_app_identity_t app = {.app_id = pxsys_string_from_cstr(row.app_id)};
    memcpy(app.publisher_root, row.publisher_root, sizeof(app.publisher_root));
    for (size_t i = 0; i < pxsys_task_manager_count(tasks); ++i) {
        pxsys_instance_snapshot_t snapshot = {.struct_size = sizeof(snapshot)};
        if (pxsys_task_manager_task(tasks, i, &pending.instance, &snapshot) == PXSYS_STATUS_OK &&
            snapshot.app && pxsys_app_identity_equal(&app, &snapshot.app->identity))
            return task_submitted(pxsys_task_manager_finish_instance(
                tasks, pending.instance, PXSYS_STOP_NORMAL), id);
    }
    return submitted(PXA_STATUS_NOT_FOUND, id);
}

static pxa_status_t manage(const char *identity, const pxa_host_package_info_t *expected,
                           pxa_host_app_action_t action,
                           const size_t *index, bool granted, pxa_operation_id_t *id) {
    pxa_status_t status = begin(MUTATE, id);
    if (status) return status;
    pxa_host_package_info_t row;
    status = lookup(identity, &row);
    if (!status && expected && (expected->mount_epoch != row.mount_epoch ||
                                expected->metadata_revision != row.metadata_revision))
        status = PXA_STATUS_BAD_STATE;
    if (!status && row.active) status = PXA_STATUS_BUSY;
    if (!status) status = pxa_host_submit_management(&row, action, index, granted,
        runtime_completed, (void *)(uintptr_t)pending.result.id);
    return submitted(status, id);
}

pxa_status_t pxa_apps_manage_snapshot(const pxa_host_package_info_t *row,
    pxa_host_app_action_t action, const size_t *permission, bool granted, pxa_operation_id_t *id) {
    if (!row) return PXA_STATUS_BAD_STATE;
    return manage(row->id, row, action, permission, granted, id);
}

pxa_status_t pxa_apps_manage(const char *identity, pxa_host_app_action_t action,
                             pxa_operation_id_t *id) {
    return manage(identity, NULL, action, NULL, false, id);
}

pxa_status_t pxa_apps_set_permission(const char *identity, size_t index, bool granted,
                                     pxa_operation_id_t *id) {
    return manage(identity, NULL, PXA_HOST_APP_ACTION_ENABLE, &index, granted, id);
}

pxa_status_t pxa_apps_install_file(const char *path, pxa_operation_id_t *id) {
    pxa_status_t status = begin(MUTATE, id);
    if (status) return status;
    return submitted(pxa_host_submit_install(path, runtime_completed,
        (void *)(uintptr_t)pending.result.id), id);
}

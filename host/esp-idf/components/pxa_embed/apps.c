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

enum { TASK_TIMEOUT_MS = 30000 };
typedef enum { LAUNCH, STOP, MUTATE, STOP_FOR_UNINSTALL } operation_kind_t;
typedef struct { uint32_t id; pxa_status_t status; } result_t;
static pxsys_standard_system_t *system_instance;
static listener_t listeners[8];
static lv_timer_t *catalog_retry;
static result_t history[8];
static uint32_t next_token, next_id;
static size_t cursor;
static struct {
    operation_kind_t kind;
    pxsys_instance_ref_t instance;
    result_t result;
    lv_timer_t *timer;
    uint32_t started;
    char uninstall_identity[PXA_HOST_PACKAGE_ID_MAX];
    uint64_t uninstall_epoch, uninstall_revision;
    bool ready;
} pending;

static pxa_status_t uninstall_after_stop(void);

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

static void cancel_catalog_retry(void) {
    if (catalog_retry) lv_timer_delete(catalog_retry);
    catalog_retry = NULL;
}

static bool has_listeners(void) {
    for (size_t i = 0; i < 8; ++i)
        if (listeners[i].token) return true;
    return false;
}

/* An installer can hold the store mutex for seconds. Only probe it after an
 * actual collision. An ordinary catalog event supersedes the deferred one. */
static void retry_catalog(lv_timer_t *timer) {
    (void)timer;
    pxa_status_t status = pxa_host_try_visit_packages(NULL, NULL, NULL);
    if (status == PXA_STATUS_WOULD_BLOCK) return;
    cancel_catalog_retry();
    emit(PXA_APPS_CATALOG, 0, status);
}

static pxa_status_t read_catalog(pxa_host_package_visitor_fn visit, void *context, size_t *total) {
    pxa_status_t status = pxa_host_try_visit_packages(visit, context, total);
    if (status == PXA_STATUS_WOULD_BLOCK && !catalog_retry && has_listeners() &&
        pxa_host_package_catalog_status() == PXA_STATUS_OK) {
        catalog_retry = lv_timer_create(retry_catalog, 100, NULL);
        if (!catalog_retry) return PXA_STATUS_RESOURCE_LIMIT;
    }
    return status;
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
    if (!has_listeners()) cancel_catalog_retry();
}

typedef struct {
    size_t offset, capacity, count, total;
    pxa_host_package_info_t *rows;
    const char *identity;
    uint64_t version;
    bool versioned;
} query_t;

static uint64_t catalog_hash(uint64_t hash, const void *data, size_t length) {
    const unsigned char *bytes = data;
    for (size_t i = 0; i < length; ++i) {
        hash ^= bytes[i];
        hash *= UINT64_C(1099511628211);
    }
    return hash;
}

static void hash_row(query_t *query, const pxa_host_package_info_t *row) {
    const unsigned char state[] = {row->installed, row->staged, row->archived,
                                   row->enabled, row->ambiguous};
    query->version = catalog_hash(query->version, row->id, strlen(row->id) + 1);
    query->version = catalog_hash(query->version, &row->mount_epoch, sizeof(row->mount_epoch));
    query->version = catalog_hash(query->version, &row->metadata_revision, sizeof(row->metadata_revision));
    query->version = catalog_hash(query->version, state, sizeof(state));
}

static void collect(void *context, const pxa_host_package_info_t *row) {
    query_t *q = context;
    if (q->versioned) hash_row(q, row);
    if (q->total++ < q->offset || q->count == q->capacity) return;
    if (!q->identity || !strcmp(q->identity, row->id)) q->rows[q->count++] = *row;
}

pxa_status_t pxa_apps_query_versioned(size_t offset, pxa_host_package_info_t *rows,
    size_t capacity, size_t *count, size_t *total, uint64_t expected_version,
    uint64_t *version) {
    if (!version || !count || !total || (!rows && capacity)) return PXA_STATUS_INVALID_ARGUMENT;
    *count = *total = 0;
    *version = 0;
    query_t q = {.offset = offset, .capacity = capacity, .rows = rows,
                 .version = UINT64_C(14695981039346656037), .versioned = true};
    pxa_status_t status = read_catalog(collect, &q, NULL);
    if (status != PXA_STATUS_OK) return status;
    status = pxa_host_package_catalog_status();
    if (status != PXA_STATUS_OK) return status;
    *version = q.version ? q.version : 1;
    if (expected_version && expected_version != *version) return PXA_STATUS_BAD_STATE;
    *count = q.count;
    *total = q.total;
    return PXA_STATUS_OK;
}

pxa_status_t pxa_apps_query(size_t offset, pxa_host_package_info_t *rows, size_t capacity,
                            size_t *count, size_t *total) {
    if (!count || !total || (!rows && capacity)) return PXA_STATUS_INVALID_ARGUMENT;
    *count = *total = 0;
    if (!capacity) return read_catalog(NULL, NULL, total);
    query_t q = {.offset = offset, .capacity = capacity, .rows = rows};
    pxa_status_t status = read_catalog(collect, &q, NULL);
    if (status != PXA_STATUS_OK) return status;
    *count = q.count;
    *total = q.total;
    return PXA_STATUS_OK;
}

static pxa_status_t lookup(const char *identity, pxa_host_package_info_t *row) {
    if (!identity || !*identity) return PXA_STATUS_INVALID_ARGUMENT;
    query_t q = {.capacity = 1, .rows = row, .identity = identity};
    pxa_status_t status = read_catalog(collect, &q, NULL);
    if (status != PXA_STATUS_OK) return status;
    if (!q.count) return PXA_STATUS_NOT_FOUND;
    if (!row->has_publisher_root || row->ambiguous) return PXA_STATUS_DENIED;
    return PXA_STATUS_OK;
}

static pxa_status_t lookup_snapshot(const char *identity, const pxa_host_package_info_t *expected,
                                    pxa_host_package_info_t *row) {
    pxa_status_t status = lookup(identity, row);
    if (status == PXA_STATUS_OK && expected &&
        (expected->mount_epoch != row->mount_epoch ||
         expected->metadata_revision != row->metadata_revision)) return PXA_STATUS_BAD_STATE;
    return status;
}

static bool find_task(pxsys_task_manager_t *tasks, const pxa_host_package_info_t *row,
                      pxsys_instance_ref_t *ref, pxsys_app_state_t *state) {
    pxsys_app_identity_t app = {.app_id = pxsys_string_from_cstr(row->app_id)};
    memcpy(app.publisher_root, row->publisher_root, sizeof(app.publisher_root));
    for (size_t i = 0; i < pxsys_task_manager_count(tasks); ++i) {
        pxsys_instance_snapshot_t snapshot = {.struct_size = sizeof(snapshot)};
        pxsys_instance_ref_t instance;
        if (pxsys_task_manager_task(tasks, i, &instance, &snapshot) != PXSYS_STATUS_OK ||
            !snapshot.app || !pxsys_app_identity_equal(&app, &snapshot.app->identity)) continue;
        *ref = instance;
        if (state) *state = snapshot.lifecycle.state;
        return true;
    }
    return false;
}

static void discard(void) {
    if (pending.timer) lv_timer_delete(pending.timer);
    memset(&pending, 0, sizeof(pending));
}

void pxa_apps_bind(pxsys_standard_system_t *system) {
    system_instance = system;
    if (!system) {
        discard();
        cancel_catalog_retry();
        memset(listeners, 0, sizeof(listeners));
    }
}

void pxa_apps_catalog_changed(void) {
    cancel_catalog_retry();
    emit(PXA_APPS_CATALOG, 0, pxa_host_package_catalog_status());
}

static void deliver(lv_timer_t *timer) {
    (void)timer;
    result_t result = pending.result;
    if (!pending.ready) result.status = PXA_STATUS_TIMED_OUT;
    if (pending.kind == STOP_FOR_UNINSTALL && result.status == PXA_STATUS_OK) {
        result.status = uninstall_after_stop();
        if (result.status == PXA_STATUS_OK) return;
    }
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
    if (pending.timer && pending.kind != MUTATE && instance.slot != PXSYS_INSTANCE_REF_INVALID_SLOT &&
        instance.generation && pending.instance.slot == instance.slot &&
        pending.instance.generation == instance.generation) {
        if (lv_tick_elaps(pending.started) >= TASK_TIMEOUT_MS) complete(PXA_STATUS_TIMED_OUT);
        else if (pending.kind == LAUNCH) complete(foreground ? PXA_STATUS_OK : PXA_STATUS_UNAVAILABLE);
        else if (!foreground) complete(PXA_STATUS_OK);
    }
    emit(PXA_APPS_RUNTIME, 0, PXA_STATUS_OK);
}

static pxa_status_t begin(operation_kind_t kind, pxa_operation_id_t *output) {
    if (!output) return PXA_STATUS_INVALID_ARGUMENT;
    *output = 0;
    if (!system_instance) return PXA_STATUS_BAD_STATE;
    if (pending.timer) return PXA_STATUS_BUSY;
    pending.timer = lv_timer_create(deliver, TASK_TIMEOUT_MS, NULL);
    if (!pending.timer) return PXA_STATUS_RESOURCE_LIMIT;
    /* User confirmation and storage I/O have no artificial deadline. */
    if (kind == MUTATE) lv_timer_pause(pending.timer);
    pending.kind = kind;
    pending.started = lv_tick_get();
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

static pxa_status_t task_submitted(pxsys_status_t status, pxa_operation_id_t operation,
                                   pxa_operation_id_t *id) {
    if (pending.result.id != operation) return PXA_STATUS_BAD_STATE;
    switch (status) {
    case PXSYS_STATUS_OK:
        complete(lv_tick_elaps(pending.started) >= TASK_TIMEOUT_MS ? PXA_STATUS_TIMED_OUT : PXA_STATUS_OK);
        break;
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

static pxa_status_t launch(const char *identity, const pxa_host_package_info_t *expected,
                           pxa_operation_id_t *id) {
    pxa_host_package_info_t row;
    pxa_status_t status = begin(LAUNCH, id);
    if (status) return status;
    status = lookup_snapshot(identity, expected, &row);
    if (status) return submitted(status, id);
    if (!row.installed || !row.enabled) return submitted(PXA_STATUS_DENIED, id);
    const pxa_operation_id_t operation = pending.result.id;
    pxsys_app_identity_t app = {.app_id = pxsys_string_from_cstr(row.app_id)};
    memcpy(app.publisher_root, row.publisher_root, sizeof(app.publisher_root));
    pxsys_task_manager_t *tasks = pxsys_standard_system_tasks(system_instance);
    pxsys_instance_ref_t ref = pxsys_instance_ref_invalid();
    (void)find_task(tasks, &row, &pending.instance, NULL);
    pxsys_status_t rc = pxsys_task_manager_resume_app(tasks, &app);
    if (pending.result.id != operation) return PXA_STATUS_BAD_STATE;
    if (rc == PXSYS_STATUS_NOT_FOUND) {
        pxsys_intent_t intent = {.struct_size = sizeof(intent),
            .action = pxsys_string_from_cstr("system.intent.main"), .target = &app};
        pending.instance = pxsys_instance_ref_invalid();
        rc = pxsys_task_manager_start(tasks, &intent, &ref);
    } else if (rc == PXSYS_STATUS_OK || rc == PXSYS_STATUS_PENDING) {
        /* A retry may find a still-starting Guest. Foregrounding that task
         * records intent, but only a matching lifecycle event proves success. */
        pxsys_app_state_t state;
        if (find_task(tasks, &row, &ref, &state) && state == PXSYS_APP_STARTING)
            rc = PXSYS_STATUS_PENDING;
    }
    if (pending.result.id != operation) return PXA_STATUS_BAD_STATE;
    pending.instance = ref;
    return task_submitted(rc, operation, id);
}

static pxa_status_t stop_task(pxsys_task_manager_t *tasks, pxsys_instance_ref_t instance,
                              pxa_operation_id_t *id) {
    const pxa_operation_id_t operation = pending.result.id;
    pending.instance = instance;
    const pxsys_status_t status = pxsys_task_manager_finish_instance(tasks, instance, PXSYS_STOP_NORMAL);
    return task_submitted(status, operation, id);
}

static pxa_status_t stop(const char *identity, const pxa_host_package_info_t *expected,
                         pxa_operation_id_t *id) {
    pxa_host_package_info_t row;
    pxa_status_t status = begin(STOP, id);
    if (status) return status;
    status = lookup_snapshot(identity, expected, &row);
    if (status) return submitted(status, id);
    pxsys_task_manager_t *tasks = pxsys_standard_system_tasks(system_instance);
    pxsys_instance_ref_t ref;
    if (find_task(tasks, &row, &ref, NULL)) return stop_task(tasks, ref, id);
    return submitted(PXA_STATUS_NOT_FOUND, id);
}

static pxa_status_t uninstall_after_stop(void) {
    pxa_host_package_info_t row;
    pxa_status_t status = lookup(pending.uninstall_identity, &row);
    if (status != PXA_STATUS_OK) return status;
    if (row.mount_epoch != pending.uninstall_epoch || row.metadata_revision != pending.uninstall_revision)
        return PXA_STATUS_BAD_STATE;
    if (row.built_in) return PXA_STATUS_DENIED;
    pxsys_instance_ref_t ref;
    if (row.active || find_task(pxsys_standard_system_tasks(system_instance), &row, &ref, NULL))
        return PXA_STATUS_BUSY;
    pending.kind = MUTATE;
    pending.ready = false;
    lv_timer_pause(pending.timer);
    return pxa_host_submit_management(&row, PXA_HOST_APP_ACTION_UNINSTALL, NULL, false,
        runtime_completed, (void *)(uintptr_t)pending.result.id);
}

static pxa_status_t manage(const char *identity, const pxa_host_package_info_t *expected,
                           pxa_host_app_action_t action,
                           const size_t *index, bool granted, pxa_operation_id_t *id) {
    pxa_status_t status = begin(MUTATE, id);
    if (status) return status;
    pxa_host_package_info_t row;
    status = lookup_snapshot(identity, expected, &row);
    if (!status && !index && action == PXA_HOST_APP_ACTION_UNINSTALL) {
        if (row.built_in) return submitted(PXA_STATUS_DENIED, id);
        pxsys_task_manager_t *tasks = pxsys_standard_system_tasks(system_instance);
        pxsys_instance_ref_t ref;
        if (find_task(tasks, &row, &ref, NULL)) {
            pending.kind = STOP_FOR_UNINSTALL;
            memcpy(pending.uninstall_identity, row.id, sizeof(pending.uninstall_identity));
            pending.uninstall_epoch = row.mount_epoch;
            pending.uninstall_revision = row.metadata_revision;
            pending.started = lv_tick_get();
            lv_timer_reset(pending.timer);
            lv_timer_resume(pending.timer);
            return stop_task(tasks, ref, id);
        }
    }
    if (!status && row.active) status = PXA_STATUS_BUSY;
    if (!status) status = pxa_host_submit_management(&row, action, index, granted,
        runtime_completed, (void *)(uintptr_t)pending.result.id);
    return submitted(status, id);
}

pxa_status_t pxa_apps_manage_snapshot(const pxa_host_package_info_t *row,
    pxa_host_app_action_t action, const size_t *permission, bool granted, pxa_operation_id_t *id) {
    if (!row) {
        if (id) *id = 0;
        return PXA_STATUS_BAD_STATE;
    }
    return manage(row->id, row, action, permission, granted, id);
}

pxa_status_t pxa_apps_launch_snapshot(const pxa_host_package_info_t *row, pxa_operation_id_t *id) {
    return launch(row ? row->id : NULL, row, id);
}

pxa_status_t pxa_apps_stop_snapshot(const pxa_host_package_info_t *row, pxa_operation_id_t *id) {
    return stop(row ? row->id : NULL, row, id);
}

pxa_status_t pxa_apps_launch(const char *identity, pxa_operation_id_t *id) {
    return launch(identity, NULL, id);
}

pxa_status_t pxa_apps_stop(const char *identity, pxa_operation_id_t *id) {
    return stop(identity, NULL, id);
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

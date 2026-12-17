// SPDX-License-Identifier: Apache-2.0
#include "../components/pxa_embed/internal.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

enum { PACKAGE_COUNT = 5, TASK_COUNT = 3, TEST_COMPLETIONS = 9 };

struct pxsys_standard_system { int unused; };
struct pxsys_task_manager { int unused; };

static pxsys_standard_system_t system_instance;
static pxsys_task_manager_t task_manager;
static pxa_host_package_info_t catalog[PACKAGE_COUNT];
static pxsys_app_descriptor_t descriptors[2];
static pxa_status_t catalog_status = PXA_STATUS_OK;
static pxa_status_t submit_status = PXA_STATUS_OK;
static bool still_starting;
static bool task_present = true;
static pxsys_status_t resume_status, start_status, stop_status;
static unsigned catalog_visits, resume_calls, start_calls, stop_calls, install_calls, manage_calls;
static pxsys_instance_ref_t launched = { .slot = 5, .generation = 3 };
static const pxsys_instance_ref_t tasks[TASK_COUNT] = {
    { .slot = 1, .generation = 7 },
    { .slot = 3, .generation = 2 },
    { .slot = 5, .generation = 3 }
};

typedef struct {
    pxa_host_completion_fn complete;
    void *context;
} host_job_t;

static host_job_t host_job;
static pxa_host_app_action_t host_action;
static pxa_host_package_info_t host_package;
static bool host_granted;
static size_t host_permission;
static unsigned catalog_events, runtime_events, completion_events;
static uint32_t first_token, replaced_token, new_token;
static unsigned first_calls, replaced_calls, new_calls;
static pxa_operation_id_t last_completed, reentrant_operation;
static bool start_on_completion;

static void init_package(size_t i, unsigned digit, const char *app_id)
{
    pxa_host_package_info_t *row = &catalog[i];
    memset(row->publisher_root, (int)(digit * 0x11), sizeof(row->publisher_root));
    memset(row->id, (int)('0' + digit), 64);
    snprintf(row->id + 64, sizeof(row->id) - 64, ":%s", app_id);
    snprintf(row->app_id, sizeof(row->app_id), "%s", app_id);
    snprintf(row->name, sizeof(row->name), "App %zu", i);
    row->has_publisher_root = true;
    row->installed = true;
    row->enabled = true;
    row->mount_epoch = 100 + i;
    row->metadata_revision = 10 + i;
}

pxsys_string_t pxsys_string_from_cstr(const char *text)
{
    return (pxsys_string_t){ .data = text, .size = strlen(text) };
}

int pxsys_app_identity_equal(const pxsys_app_identity_t *left, const pxsys_app_identity_t *right)
{
    return left->app_id.size == right->app_id.size &&
           memcmp(left->app_id.data, right->app_id.data, left->app_id.size) == 0 &&
           memcmp(left->publisher_root, right->publisher_root, sizeof(left->publisher_root)) == 0;
}

pxsys_instance_ref_t pxsys_instance_ref_invalid(void)
{
    return (pxsys_instance_ref_t){ .slot = PXSYS_INSTANCE_REF_INVALID_SLOT };
}

pxa_status_t pxa_host_package_catalog_status(void) { return catalog_status; }

static bool metadata_busy;
static unsigned probes;
pxa_status_t pxa_host_try_visit_packages(pxa_host_package_visitor_fn visit,
                                         void *context, size_t *count)
{
    if (count) *count = 0;
    if (catalog_status != PXA_STATUS_OK) return catalog_status;
    if (!visit && !count) ++probes;
    if (metadata_busy) return PXA_STATUS_WOULD_BLOCK;
    if (count) *count = PACKAGE_COUNT;
    if (!visit) return PXA_STATUS_OK;
    ++catalog_visits;
    for (size_t i = 0; i < PACKAGE_COUNT; ++i) visit(context, &catalog[i]);
    return PXA_STATUS_OK;
}

pxsys_task_manager_t *pxsys_standard_system_tasks(pxsys_standard_system_t *system)
{
    assert(system == &system_instance);
    return &task_manager;
}

pxsys_status_t pxsys_task_manager_resume_app(pxsys_task_manager_t *manager,
                                            const pxsys_app_identity_t *app)
{
    assert(manager == &task_manager && pxsys_app_identity_equal(app, &descriptors[1].identity));
    ++resume_calls;
    return resume_status;
}

pxsys_status_t pxsys_task_manager_start(pxsys_task_manager_t *manager,
    const pxsys_intent_t *intent, pxsys_instance_ref_t *instance)
{
    assert(manager == &task_manager && intent->struct_size == sizeof(*intent));
    assert(intent->action.size == sizeof("system.intent.main") - 1);
    assert(memcmp(intent->action.data, "system.intent.main", intent->action.size) == 0);
    assert(pxsys_app_identity_equal(intent->target, &descriptors[1].identity));
    ++start_calls;
    if (start_status == PXSYS_STATUS_PENDING || start_status == PXSYS_STATUS_OK)
        *instance = launched;
    return start_status;
}

size_t pxsys_task_manager_count(const pxsys_task_manager_t *manager)
{
    assert(manager == &task_manager);
    return TASK_COUNT;
}

pxsys_status_t pxsys_task_manager_task(const pxsys_task_manager_t *manager, size_t index,
    pxsys_instance_ref_t *instance, pxsys_instance_snapshot_t *snapshot)
{
    assert(manager == &task_manager && index < TASK_COUNT &&
           snapshot->struct_size == sizeof(*snapshot));
    *instance = tasks[index];
    if (!index || (index == 2 && !task_present)) return PXSYS_STATUS_NOT_FOUND;
    snapshot->app = &descriptors[index - 1];
    if (still_starting) snapshot->lifecycle.state = PXSYS_APP_STARTING;
    return PXSYS_STATUS_OK;
}

pxsys_status_t pxsys_task_manager_finish_instance(pxsys_task_manager_t *manager,
    pxsys_instance_ref_t instance, pxsys_stop_reason_t reason)
{
    assert(manager == &task_manager && reason == PXSYS_STOP_NORMAL);
    assert(instance.slot == tasks[2].slot && instance.generation == tasks[2].generation);
    ++stop_calls;
    return stop_status;
}

pxa_status_t pxa_host_submit_install(const char *path, pxa_host_completion_fn complete, void *context)
{
    assert(strcmp(path, "/apps/test.pxa") == 0);
    ++install_calls;
    if (submit_status == PXA_STATUS_OK) host_job = (host_job_t){ complete, context };
    return submit_status;
}

pxa_status_t pxa_host_submit_management(const pxa_host_package_info_t *package,
    pxa_host_app_action_t action, const size_t *permission, bool granted,
    pxa_host_completion_fn complete, void *context)
{
    ++manage_calls;
    host_package = *package;
    host_action = action;
    host_permission = permission ? *permission : SIZE_MAX;
    host_granted = granted;
    if (submit_status == PXA_STATUS_OK) host_job = (host_job_t){ complete, context };
    return submit_status;
}

static void pump(void)
{
    lv_tick_inc(2);
    (void)lv_timer_handler();
}

static void observe(void *context, const pxa_apps_event_t *event)
{
    assert(context == &system_instance);
    switch (event->type) {
    case PXA_APPS_CATALOG:
        assert(event->operation == 0 && event->status == catalog_status);
        ++catalog_events;
        break;
    case PXA_APPS_RUNTIME:
        assert(event->operation == 0);
        ++runtime_events;
        break;
    case PXA_APPS_COMPLETED: {
        pxa_status_t status;
        assert(pxa_operation_get(event->operation, &status) == PXA_STATUS_OK);
        assert(status == event->status);
        ++completion_events;
        last_completed = event->operation;
        if (start_on_completion) {
            start_on_completion = false;
            assert(pxa_apps_install_file("/apps/test.pxa", &reentrant_operation) == PXA_STATUS_OK);
        }
        break;
    }
    }
}

static void count_catalog(void *context, const pxa_apps_event_t *event)
{
    assert(event->type == PXA_APPS_CATALOG);
    ++*(unsigned *)context;
}

static void replace_during_dispatch(void *context, const pxa_apps_event_t *event)
{
    assert(context == &first_calls && event->type == PXA_APPS_CATALOG);
    ++first_calls;
    pxa_apps_unsubscribe(replaced_token);
    assert(pxa_apps_subscribe(count_catalog, &new_calls, &new_token) == PXA_STATUS_OK);
    assert(new_token != first_token && new_token != replaced_token);
    pxa_apps_unsubscribe(first_token);
    pxa_apps_catalog_changed();
}

static void check_result(pxa_operation_id_t id, pxa_status_t expected)
{
    pxa_status_t value;
    assert(id && pxa_operation_get(id, &value) == PXA_STATUS_OK);
    assert(value == expected && last_completed == id);
}

static void check_pending(pxa_operation_id_t id)
{
    pxa_status_t result;
    assert(id && pxa_operation_get(id, &result) == PXA_STATUS_WOULD_BLOCK);
}

static void test_query_and_subscriptions(void)
{
    pxa_host_package_info_t page[2];
    size_t count = 99, total = 99;
    assert(pxa_apps_query(0, NULL, 1, &count, &total) == PXA_STATUS_INVALID_ARGUMENT);
    catalog_status = PXA_STATUS_WOULD_BLOCK;
    const unsigned visits = catalog_visits;
    assert(pxa_apps_query(0, page, 2, &count, &total) == PXA_STATUS_WOULD_BLOCK);
    assert(count == 0 && total == 0 && catalog_visits == visits);
    catalog_status = PXA_STATUS_UNAVAILABLE;
    assert(pxa_apps_query(0, page, 2, &count, &total) == PXA_STATUS_UNAVAILABLE);
    assert(count == 0 && total == 0 && catalog_visits == visits);
    catalog_status = PXA_STATUS_OK;

    assert(pxa_apps_query(0, page, 2, &count, &total) == PXA_STATUS_OK);
    assert(count == 2 && total == PACKAGE_COUNT);
    assert(strcmp(page[0].app_id, page[1].app_id) == 0);
    assert(strcmp(page[0].id, page[1].id) != 0);
    catalog[0].name[0] = 'X';
    assert(strcmp(page[0].name, "App 0") == 0);
    catalog[0].name[0] = 'A';
    assert(pxa_apps_query(4, page, 2, &count, &total) == PXA_STATUS_OK);
    assert(count == 1 && total == PACKAGE_COUNT && !strcmp(page[0].id, catalog[4].id));
    assert(pxa_apps_query(SIZE_MAX, page, 2, &count, &total) == PXA_STATUS_OK);
    assert(count == 0 && total == PACKAGE_COUNT);
    assert(pxa_apps_query(0, NULL, 0, &count, &total) == PXA_STATUS_OK);
    assert(count == 0 && total == PACKAGE_COUNT);

    uint64_t first_version, version;
    assert(pxa_apps_query_versioned(0, page, 2, &count, &total, 0, &first_version) == PXA_STATUS_OK);
    assert(first_version && count == 2 && total == PACKAGE_COUNT);
    assert(pxa_apps_query_versioned(2, page, 2, &count, &total, first_version, &version)
           == PXA_STATUS_OK && version == first_version && count == 2);
    ++catalog[0].metadata_revision;
    assert(pxa_apps_query_versioned(4, page, 2, &count, &total, first_version, &version)
           == PXA_STATUS_BAD_STATE && version && version != first_version && !count && !total);
    assert(pxa_apps_query_versioned(0, page, 2, &count, &total, 0, &first_version)
           == PXA_STATUS_OK && first_version == version);

    assert(pxa_apps_subscribe(replace_during_dispatch, &first_calls, &first_token) == PXA_STATUS_OK);
    assert(pxa_apps_subscribe(count_catalog, &replaced_calls, &replaced_token) == PXA_STATUS_OK);
    pxa_apps_catalog_changed();
    assert(first_calls == 1 && replaced_calls == 0 && new_calls == 1 && catalog_events == 2);
    pxa_apps_catalog_changed();
    assert(first_calls == 1 && replaced_calls == 0 && new_calls == 2 && catalog_events == 3);
    pxa_apps_unsubscribe(new_token);

    uint32_t tokens[7], overflow;
    for (size_t i = 0; i < sizeof(tokens) / sizeof(tokens[0]); ++i)
        assert(pxa_apps_subscribe(count_catalog, &new_calls, &tokens[i]) == PXA_STATUS_OK);
    assert(pxa_apps_subscribe(count_catalog, &new_calls, &overflow) == PXA_STATUS_RESOURCE_LIMIT);
    for (size_t i = 0; i < sizeof(tokens) / sizeof(tokens[0]); ++i)
        pxa_apps_unsubscribe(tokens[i]);
}

static void test_tasks(void)
{
    pxa_operation_id_t id = 12;
    pxa_status_t result;
    assert(pxa_apps_launch("example", &id) == PXA_STATUS_NOT_FOUND && id == 0);
    assert(pxa_apps_launch(catalog[2].id, &id) == PXA_STATUS_DENIED && id == 0);
    assert(pxa_apps_launch(catalog[3].id, &id) == PXA_STATUS_DENIED && id == 0);
    assert(pxa_apps_launch(catalog[4].id, &id) == PXA_STATUS_DENIED && id == 0);
    assert(resume_calls == 0 && start_calls == 0);
    assert(pxa_apps_stop(catalog[4].id, &id) == PXA_STATUS_NOT_FOUND && id == 0);
    pxa_host_package_info_t stale_package = catalog[1];
    ++stale_package.mount_epoch;
    assert(pxa_apps_launch_snapshot(&stale_package, &id) == PXA_STATUS_BAD_STATE && !id);
    assert(pxa_apps_stop_snapshot(&stale_package, &id) == PXA_STATUS_BAD_STATE && !id);

    resume_status = PXSYS_STATUS_DENIED;
    assert(pxa_apps_launch(catalog[1].id, &id) == PXA_STATUS_DENIED && id == 0);
    assert(resume_calls == 1 && start_calls == 0);
    resume_status = PXSYS_STATUS_NOT_FOUND;
    start_status = PXSYS_STATUS_PENDING;
    assert(pxa_apps_launch(catalog[1].id, &id) == PXA_STATUS_OK);
    check_pending(id);
    pxa_operation_id_t busy = 12;
    assert(pxa_apps_install_file("/apps/test.pxa", &busy) == PXA_STATUS_BUSY && busy == 0);
    assert(install_calls == 0);

    pxsys_instance_ref_t stale = launched;
    --stale.generation;
    pxa_apps_task_changed(stale, true);
    pxa_apps_task_changed(tasks[1], true);
    pump();
    check_pending(id);
    pxa_apps_task_changed(launched, true);
    check_pending(id);
    pump();
    check_result(id, PXA_STATUS_OK);
    assert(runtime_events == 3);

    stop_status = PXSYS_STATUS_PENDING;
    assert(pxa_apps_stop(catalog[1].id, &id) == PXA_STATUS_OK && stop_calls == 1);
    pxa_apps_task_changed(launched, true);
    pxa_apps_task_changed(stale, false);
    pump();
    check_pending(id);
    pxa_apps_task_changed(launched, false);
    pump();
    check_result(id, PXA_STATUS_OK);

    assert(pxa_apps_launch(catalog[1].id, &id) == PXA_STATUS_OK);
    pxa_apps_task_changed(launched, false);
    pump();
    check_result(id, PXA_STATUS_UNAVAILABLE);

    assert(pxa_apps_launch(catalog[1].id, &id) == PXA_STATUS_OK);
    lv_tick_inc(30001);
    pxa_apps_task_changed(launched, true);
    pump();
    check_result(id, PXA_STATUS_TIMED_OUT);
    ++launched.generation;
    assert(pxa_apps_launch(catalog[1].id, &id) == PXA_STATUS_OK);
    pxa_apps_task_changed(tasks[2], true);
    pump();
    check_pending(id);
    pxa_apps_task_changed(launched, true);
    pump();
    check_result(id, PXA_STATUS_OK);

    resume_status = PXSYS_STATUS_OK;
    const unsigned starts = start_calls;
    assert(pxa_apps_launch(catalog[1].id, &id) == PXA_STATUS_OK);
    pump();
    check_result(id, PXA_STATUS_OK);
    assert(start_calls == starts);
    still_starting = true;
    assert(pxa_apps_launch(catalog[1].id, &id) == PXA_STATUS_OK);
    pump();
    check_pending(id);
    pxa_apps_task_changed(tasks[2], true);
    pump();
    check_result(id, PXA_STATUS_OK);
    still_starting = false;
    assert(pxa_operation_get(0, &result) == PXA_STATUS_INVALID_ARGUMENT);
}

static void test_host_operations(void)
{
    pxa_operation_id_t id, next;
    pxa_host_package_info_t stale = catalog[1];
    ++stale.metadata_revision;
    assert(pxa_apps_manage_snapshot(&stale, PXA_HOST_APP_ACTION_UNINSTALL, NULL, false, &id)
           == PXA_STATUS_BAD_STATE && !id && !manage_calls);
    stale = catalog[1];
    ++stale.mount_epoch;
    assert(pxa_apps_manage_snapshot(&stale, PXA_HOST_APP_ACTION_ARCHIVE, NULL, false, &id)
           == PXA_STATUS_BAD_STATE && !id && !manage_calls);
    pxa_status_t result;
    submit_status = PXA_STATUS_IO_ERROR;
    assert(pxa_apps_install_file("/apps/test.pxa", &id) == PXA_STATUS_IO_ERROR && id == 0);
    submit_status = PXA_STATUS_OK;

    catalog[1].active = true;
    assert(pxa_apps_manage(catalog[1].id, PXA_HOST_APP_ACTION_ARCHIVE, &id) == PXA_STATUS_BUSY);
    assert(!id && manage_calls == 0);
    catalog[1].active = false;
    assert(pxa_apps_manage(catalog[1].id, PXA_HOST_APP_ACTION_ARCHIVE, &id) == PXA_STATUS_OK);
    assert(!strcmp(host_package.id, catalog[1].id) && host_action == PXA_HOST_APP_ACTION_ARCHIVE);
    assert(host_package.mount_epoch == catalog[1].mount_epoch &&
           host_package.metadata_revision == catalog[1].metadata_revision &&
           host_permission == SIZE_MAX);
    lv_tick_inc(45000);
    pump();
    check_pending(id);
    host_job_t completed = host_job;
    start_on_completion = true;
    completed.complete(completed.context, PXA_STATUS_DENIED);
    check_pending(id);
    pump();
    check_result(id, PXA_STATUS_DENIED);
    check_pending(reentrant_operation);

    completed.complete(completed.context, PXA_STATUS_OK);
    pump();
    check_pending(reentrant_operation);
    host_job.complete(host_job.context, PXA_STATUS_OK);
    pump();
    check_result(reentrant_operation, PXA_STATUS_OK);

    assert(pxa_apps_set_permission(catalog[1].id, 17, true, &next) == PXA_STATUS_OK);
    assert(host_permission == 17 && host_granted && !strcmp(host_package.id, catalog[1].id));
    host_job.complete(host_job.context, PXA_STATUS_CANCELLED);
    pump();
    check_result(next, PXA_STATUS_CANCELLED);

    pxa_operation_id_t completed_ids[TEST_COMPLETIONS];
    for (size_t i = 0; i < TEST_COMPLETIONS; ++i) {
        assert(pxa_apps_install_file("/apps/test.pxa", &completed_ids[i]) == PXA_STATUS_OK);
        host_job.complete(host_job.context, PXA_STATUS_OK);
        pump();
        check_result(completed_ids[i], PXA_STATUS_OK);
    }
    assert(pxa_operation_get(completed_ids[0], &result) == PXA_STATUS_NOT_FOUND);
    assert(pxa_operation_get(completed_ids[1], &result) == PXA_STATUS_OK && result == PXA_STATUS_OK);
}

static void test_busy_catalog(void)
{
    size_t count = 4, total = 4;
    uint64_t version = 45;
    pxa_host_package_info_t row;
    const unsigned before = catalog_events, visits = catalog_visits;
    metadata_busy = true;
    assert(pxa_apps_query(0, NULL, 0, &count, &total) == PXA_STATUS_WOULD_BLOCK);
    assert(!count && !total);
    assert(pxa_apps_query(0, &row, 1, &count, &total) == PXA_STATUS_WOULD_BLOCK);
    assert(pxa_apps_query_versioned(0, &row, 1, &count, &total, 0, &version) == PXA_STATUS_WOULD_BLOCK);
    assert(!count && !total && !version);
    pxa_operation_id_t op = 42;
    assert(pxa_apps_launch(catalog[1].id, &op) == PXA_STATUS_WOULD_BLOCK && !op);
    lv_tick_inc(101);
    pump();
    assert(probes == 1 && catalog_events == before && catalog_visits == visits);
    metadata_busy = false;
    lv_tick_inc(101);
    pump();
    assert(probes == 2 && catalog_events == before + 1 && catalog_visits == visits);
    assert(pxa_apps_query(0, &row, 1, &count, &total) == PXA_STATUS_OK);
    assert(count == 1 && total == PACKAGE_COUNT);
    metadata_busy = true;
    assert(pxa_apps_query(0, &row, 1, &count, &total) == PXA_STATUS_WOULD_BLOCK);
    metadata_busy = false;
    pxa_apps_catalog_changed();
    lv_tick_inc(201);
    pump();
    assert(probes == 2 && catalog_events == before + 2);
}

static void test_unbind(void)
{
    pxa_operation_id_t id, replacement;
    pxa_status_t result;
    assert(pxa_apps_install_file("/apps/test.pxa", &id) == PXA_STATUS_OK);
    host_job_t obsolete = host_job;
    size_t count, total;
    metadata_busy = true;
    assert(pxa_apps_query(0, NULL, 0, &count, &total) == PXA_STATUS_WOULD_BLOCK);
    pxa_apps_bind(NULL);
    metadata_busy = false;
    lv_tick_inc(201);
    pump();
    assert(probes == 2);
    assert(pxa_operation_get(id, &result) == PXA_STATUS_NOT_FOUND);
    assert(pxa_apps_install_file("/apps/test.pxa", &replacement) == PXA_STATUS_BAD_STATE);
    const unsigned events = catalog_events;
    pxa_apps_catalog_changed();
    assert(catalog_events == events);
    pxa_apps_bind(&system_instance);

    assert(pxa_apps_install_file("/apps/test.pxa", &replacement) == PXA_STATUS_OK);
    obsolete.complete(obsolete.context, PXA_STATUS_OK);
    pump();
    check_pending(replacement);
    host_job.complete(host_job.context, PXA_STATUS_OK);
    pump();
    assert(pxa_operation_get(replacement, &result) == PXA_STATUS_OK && result == PXA_STATUS_OK);
    pxa_apps_bind(NULL);
}

static void test_uninstall(void)
{
    pxa_operation_id_t id;
    const char *identity = catalog[1].id;
    const unsigned submissions = manage_calls;
    catalog[1].active = true;
    stop_status = PXSYS_STATUS_DENIED;
    assert(pxa_apps_manage(identity, PXA_HOST_APP_ACTION_UNINSTALL, &id) == PXA_STATUS_DENIED);
    assert(!id && manage_calls == submissions);

    stop_status = PXSYS_STATUS_PENDING;
    const unsigned stops = stop_calls;
    assert(pxa_apps_manage(identity, PXA_HOST_APP_ACTION_UNINSTALL, &id) == PXA_STATUS_OK);
    assert(stop_calls == stops + 1 && manage_calls == submissions);
    pxsys_instance_ref_t obsolete = tasks[2];
    --obsolete.generation;
    pxa_apps_task_changed(obsolete, false);
    pump();
    check_pending(id);

    ++catalog[1].mount_epoch;
    task_present = false;
    catalog[1].active = false;
    pxa_apps_task_changed(tasks[2], false);
    pump();
    check_result(id, PXA_STATUS_BAD_STATE);
    assert(manage_calls == submissions);

    task_present = true;
    assert(pxa_apps_manage(identity, PXA_HOST_APP_ACTION_UNINSTALL, &id) == PXA_STATUS_OK);
    lv_tick_inc(30001);
    task_present = false;
    pxa_apps_task_changed(tasks[2], false);
    pump();
    check_result(id, PXA_STATUS_TIMED_OUT);
    assert(manage_calls == submissions);

    task_present = true;
    assert(pxa_apps_manage(identity, PXA_HOST_APP_ACTION_UNINSTALL, &id) == PXA_STATUS_OK);
    pxa_apps_task_changed(tasks[2], false);
    pump();
    check_result(id, PXA_STATUS_BUSY);
    assert(manage_calls == submissions);

    catalog[1].active = true;
    pxa_host_package_info_t snapshot = catalog[1];
    assert(pxa_apps_manage_snapshot(&snapshot, PXA_HOST_APP_ACTION_UNINSTALL, NULL, false, &id)
           == PXA_STATUS_OK);
    task_present = false;
    catalog[1].active = false;
    pxa_apps_task_changed(tasks[2], false);
    assert(manage_calls == submissions);
    pump();
    assert(manage_calls == submissions + 1 && host_action == PXA_HOST_APP_ACTION_UNINSTALL);
    assert(!strcmp(host_package.id, snapshot.id) && host_package.mount_epoch == snapshot.mount_epoch);
    assert(host_package.metadata_revision == snapshot.metadata_revision);
    check_pending(id);
    host_job.complete(host_job.context, PXA_STATUS_OK);
    pump();
    check_result(id, PXA_STATUS_OK);
}

int main(void)
{
    lv_init();
    init_package(0, 1, "example");
    init_package(1, 2, "example");
    init_package(2, 3, "unsigned");
    init_package(3, 4, "ambiguous");
    init_package(4, 5, "disabled");
    catalog[2].has_publisher_root = false;
    catalog[3].ambiguous = true;
    catalog[4].enabled = false;
    for (size_t i = 0; i < 2; ++i) {
        descriptors[i].identity.app_id = pxsys_string_from_cstr(catalog[i].app_id);
        memcpy(descriptors[i].identity.publisher_root, catalog[i].publisher_root,
               sizeof(descriptors[i].identity.publisher_root));
    }
    uint32_t token;
    assert(pxa_apps_subscribe(observe, &system_instance, &token) == PXA_STATUS_BAD_STATE);
    pxa_apps_bind(&system_instance);
    assert(pxa_apps_subscribe(observe, &system_instance, &token) == PXA_STATUS_OK);
    test_query_and_subscriptions();
    test_tasks();
    test_host_operations();
    assert(completion_events == 19);
    test_uninstall();
    test_busy_catalog();
    test_unbind();
    lv_deinit();
    puts("apps_test passed");
    return 0;
}

// SPDX-License-Identifier: Apache-2.0
#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include "pxa/pxa_host.h"
#include "pxa_esp_package_store.h"
#include "pxa_package_identity_match.h"
#include "pxa_host_command.h"

static struct {
    bool initialized, cooperative_active, shutdown_complete, graceful_stop_active;
    struct { char active_identity[130]; } activation;
    char deferred_launch_identity[130];
} g_host;
static bool g_native_move, g_native_file, g_store_install;
static struct { unsigned prompt_id; } g_store_uninstall;
static pxa_esp_package_record_t record;
static void *queued;
static unsigned completions, actions, writes, notified;
static bool accept, write_ok;
static pxa_status_t outcome;

static bool pxa_esp_ime_active(void) { return false; }
static bool post_command(const pxa_esp_host_command_t *command) {
    assert(!queued && command->type == PXA_ESP_HOST_CMD_MANAGE);
    if (accept) queued = command->payload.manage;
    return accept;
}
size_t pxa_esp_package_store_visit(pxa_esp_package_view_t view,
    pxa_esp_package_record_visitor_fn visit, void *context) {
    assert(view == PXA_ESP_PACKAGE_VIEW_MANAGED);
    (void)visit(&record, context);
    return 1;
}
bool pxa_esp_package_store_set_permission(const char *identity, size_t index, bool granted) {
    assert(!strcmp(identity, record.id) && index == 1 && granted);
    ++writes;
    return write_ok;
}
bool pxa_host_manage_app(pxa_host_app_action_t action, const char *identity) {
    assert(!strcmp(identity, record.id) && action == PXA_HOST_APP_ACTION_UNINSTALL);
    ++actions;
    return write_ok;
}
void pxa_host_notify_catalog_changed(void) { ++notified; }
static void completed(void *context, pxa_status_t result) {
    assert(context == &outcome);
    ++completions;
    outcome = result;
}
#include "pxa_host_management.inc"

static pxa_status_t submit(const pxa_host_package_info_t *row, const size_t *index) {
    return pxa_host_submit_management(row, PXA_HOST_APP_ACTION_UNINSTALL, index, true,
                                      completed, &outcome);
}
static void run(pxa_status_t expected) {
    unsigned before = completions;
    assert(queued);
    management_execute(queued);
    queued = NULL;
    assert(completions == before + 1 && outcome == expected);
}
int main(void) {
    pxa_host_package_info_t row = {.permission_count = 2, .mount_epoch = 7, .metadata_revision = 9};
    memset(row.id, 'a', 64);
    strcpy(row.id + 64, ":game");
    strcpy(record.id, row.id);
    record.mount_epoch = row.mount_epoch;
    record.metadata_revision = row.metadata_revision;
    size_t index = 2;
    assert(submit(&row, &index) == PXA_STATUS_INVALID_ARGUMENT);
    assert(submit(&row, NULL) == PXA_STATUS_UNAVAILABLE);
    g_host.initialized = true;
    assert(submit(&row, NULL) == PXA_STATUS_BUSY && !queued && !completions);
    accept = true;
    assert(submit(&row, NULL) == PXA_STATUS_OK);
    ++record.mount_epoch;
    run(PXA_STATUS_BAD_STATE);
    --record.mount_epoch;
    assert(submit(&row, NULL) == PXA_STATUS_OK);
    ++record.metadata_revision;
    run(PXA_STATUS_BAD_STATE);
    --record.metadata_revision;
    assert(submit(&row, NULL) == PXA_STATUS_OK);
    record.ambiguous = true;
    run(PXA_STATUS_BAD_STATE);
    record.ambiguous = false;
    assert(submit(&row, NULL) == PXA_STATUS_OK);
    g_native_file = true;
    run(PXA_STATUS_BUSY);
    g_native_file = false;
    assert(!actions && !writes);
    assert(submit(&row, NULL) == PXA_STATUS_OK);
    run(PXA_STATUS_IO_ERROR);
    write_ok = true;
    assert(submit(&row, NULL) == PXA_STATUS_OK);
    run(PXA_STATUS_OK);
    index = 1;
    assert(submit(&row, &index) == PXA_STATUS_OK);
    index = 0;
    memset(&row, 0, sizeof(row));
    run(PXA_STATUS_OK);
    assert(actions == 2 && writes == 1 && notified == 1);
    return 0;
}

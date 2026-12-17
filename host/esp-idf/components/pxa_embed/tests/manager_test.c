// SPDX-License-Identifier: Apache-2.0
// Host regression using LVGL 9 with stubbed application operations.
#include "../internal.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

static pxa_apps_listener_t listener;
static void *listener_context;
static pxa_status_t catalog_status = PXA_STATUS_WOULD_BLOCK;
static uint64_t epoch = 1, revision = 1, ordering = 1;
static bool running, granted, reject_subscription;
static unsigned queries, permission_queries, unsubscribes, picks;
static unsigned launches, stops, writes, manages;
static size_t permission_index;
static pxa_host_app_action_t manage_action;
static pxa_operation_id_t operation;
static lv_obj_t *delete_on_launch;
static uint32_t token_id;

pxa_status_t pxa_apps_subscribe(pxa_apps_listener_t callback, void *context, uint32_t *token)
{
    if (reject_subscription) return PXA_STATUS_RESOURCE_LIMIT;
    assert(listener == NULL);
    listener = callback;
    listener_context = context;
    *token = ++token_id;
    return PXA_STATUS_OK;
}

void pxa_apps_unsubscribe(uint32_t token)
{
    assert(token == token_id && listener);
    listener = NULL;
    listener_context = NULL;
    ++unsubscribes;
}

pxa_status_t pxa_apps_query_versioned(size_t offset, pxa_host_package_info_t *rows,
    size_t capacity, size_t *count, size_t *total, uint64_t expected_version,
    uint64_t *version)
{
    ++queries;
    assert(capacity == 4);
    *count = *total = 0;
    *version = 0;
    if (catalog_status != PXA_STATUS_OK) return catalog_status;
    *version = (epoch << 32) + (revision << 16) + ordering;
    if (expected_version && expected_version != *version) return PXA_STATUS_BAD_STATE;
    *total = 6;
    for (; *count < capacity && offset + *count < *total; ++*count) {
        const size_t number = offset + *count + 1;
        pxa_host_package_info_t *row = &rows[*count];
        *row = (pxa_host_package_info_t){
            .installed = true, .enabled = true, .has_private_data = true,
            .active = number == 5 && running, .mount_epoch = epoch,
            .metadata_revision = revision, .permission_count = 4,
        };
        snprintf(row->name, sizeof(row->name), "App %zu", number);
        snprintf(row->id, sizeof(row->id), "publisher:app%zu", number);
    }
    return PXA_STATUS_OK;
}

pxa_status_t pxa_apps_launch_snapshot(const pxa_host_package_info_t *row, pxa_operation_id_t *id)
{
    assert(row && !strcmp(row->id, "publisher:app5") &&
           row->mount_epoch == epoch && row->metadata_revision == revision);
    ++launches;
    *id = ++operation;
    if (delete_on_launch) lv_obj_delete(delete_on_launch);
    return PXA_STATUS_OK;
}

pxa_status_t pxa_apps_stop_snapshot(const pxa_host_package_info_t *row, pxa_operation_id_t *id)
{
    assert(row && !strcmp(row->id, "publisher:app5") &&
           row->mount_epoch == epoch && row->metadata_revision == revision);
    ++stops;
    *id = ++operation;
    return PXA_STATUS_OK;
}

pxa_status_t pxa_apps_manage_snapshot(const pxa_host_package_info_t *row,
    pxa_host_app_action_t action, const size_t *index, bool request, pxa_operation_id_t *id)
{
    assert(row && !strcmp(row->id, "publisher:app5"));
    assert(row->mount_epoch == epoch && row->metadata_revision == revision);
    if (index) {
        assert(request);
        permission_index = *index;
        ++writes;
    } else {
        ++manages;
        manage_action = action;
    }
    *id = ++operation;
    return PXA_STATUS_OK;
}

size_t pxa_host_list_app_permissions(const char *identity,
                                     pxa_host_app_permission_t *permissions,
                                     size_t capacity)
{
    assert(strcmp(identity, "publisher:app5") == 0 && capacity == 4);
    ++permission_queries;
    for (size_t i = 0; i < capacity; ++i) {
        permissions[i] = (pxa_host_app_permission_t){ .granted = i == 3 && granted };
        snprintf(permissions[i].name, sizeof(permissions[i].name), "Permission %zu", i);
    }
    return capacity;
}

bool pxa_embed_can_select_file(void) { return true; }
void pxa_embed_select_file(void) { ++picks; }

static void notify(pxa_apps_event_type_t type, pxa_operation_id_t id)
{
    const pxa_apps_event_t event = {.type = type, .operation = id, .status = PXA_STATUS_OK};
    assert(listener);
    listener(listener_context, &event);
}

static lv_obj_t *find(lv_obj_t *root, const lv_obj_class_t *type, const char *text)
{
    if (lv_obj_check_type(root, type) && (!text || strcmp(lv_label_get_text(root), text) == 0))
        return root;
    for (uint32_t i = 0; i < lv_obj_get_child_count(root); ++i) {
        lv_obj_t *match = find(lv_obj_get_child(root, i), type, text);
        if (match) return match;
    }
    return NULL;
}

static lv_obj_t *label(lv_obj_t *parent, const char *text)
{
    return find(parent, &lv_label_class, text);
}

static void redraw(void)
{
    lv_tick_inc(2);
    (void)lv_timer_handler();
}

static void press(lv_obj_t *parent, const char *text)
{
    lv_obj_t *found = label(parent, text);
    assert(found);
    lv_obj_t *button = lv_obj_get_parent(found);
    assert(!lv_obj_has_state(button, LV_STATE_DISABLED));
    (void)lv_obj_send_event(button, LV_EVENT_CLICKED, NULL);
}

int main(void)
{
    lv_init();
    lv_group_t *group = lv_group_create();
    lv_group_set_default(group);
    lv_display_t *display = lv_display_create(320, 240);
    assert(display);
    lv_obj_t *screen = lv_display_get_screen_active(display);
    lv_obj_t *parent = lv_obj_create(screen);
    lv_obj_set_size(parent, 320, 240);
    lv_obj_set_style_pad_all(parent, 0, 0);

    reject_subscription = true;
    assert(pxa_embed_manager_mount(parent) == PXA_STATUS_RESOURCE_LIMIT);
    assert(!listener && !lv_obj_get_child_count(parent));
    reject_subscription = false;
    assert(pxa_embed_manager_mount(parent) == PXA_STATUS_OK);
    assert(pxa_embed_manager_mount(parent) == PXA_STATUS_OK);
    assert(label(parent, "Loading apps...") && !label(parent, "No apps"));

    catalog_status = PXA_STATUS_OK;
    notify(PXA_APPS_CATALOG, 0);
    redraw();
    assert(lv_obj_is_visible(label(parent, "App 4  (Enabled)")));
    assert(lv_obj_is_visible(label(parent, "Next")));
    assert(!label(parent, "App 5  (Enabled)"));
    press(parent, "Install");
    assert(picks == 1);
    // A change before the catalog notification still invalidates continuation.
    ++ordering;
    press(parent, "Next");
    redraw();
    assert(label(parent, "App 4  (Enabled)") && !label(parent, "App 5  (Enabled)"));
    press(parent, "Next");
    redraw();
    lv_group_focus_obj(lv_obj_get_parent(label(parent, "App 5  (Enabled)")));
    press(parent, "App 5  (Enabled)");
    redraw();
    lv_obj_t *permissions = lv_obj_get_parent(label(parent, "Permissions"));
    lv_obj_t *details = lv_obj_get_parent(permissions);
    lv_group_focus_obj(permissions);
    lv_obj_scroll_to_y(details, 36, LV_ANIM_OFF);
    const int32_t scroll = lv_obj_get_scroll_y(details);
    assert(scroll > 0);
    press(parent, "Permissions");
    redraw();
    assert(pxa_embed_manager_back());
    redraw();
    assert(lv_group_get_focused(group) == lv_obj_get_parent(label(parent, "Permissions")));
    assert(lv_obj_get_scroll_y(details) == scroll);
    assert(pxa_embed_manager_back());
    redraw();
    assert(lv_group_get_focused(group) == lv_obj_get_parent(label(parent, "App 5  (Enabled)")));
    press(parent, "App 5  (Enabled)");
    redraw();
    press(parent, "Open");
    assert(launches == 1);
    running = true;
    notify(PXA_APPS_COMPLETED, operation);
    redraw();
    press(parent, "Uninstall");
    assert(label(parent, "Stop and uninstall this app? Its private data will be removed."));
    assert(pxa_embed_manager_back());
    press(parent, "Stop");
    assert(stops == 1);
    running = false;
    notify(PXA_APPS_COMPLETED, operation);
    redraw();

    lv_group_focus_obj(lv_obj_get_parent(label(parent, "Archive")));
    press(parent, "Archive");
    assert(label(parent, "Confirm") && manages == 0);
    assert(lv_group_get_focused(group) == lv_obj_get_parent(label(parent, "Cancel")));
    assert(pxa_embed_manager_back());
    assert(!label(parent, "Confirm"));
    assert(lv_group_get_focused(group) == lv_obj_get_parent(label(parent, "Archive")));
    press(parent, "Clear data");
    press(parent, "Confirm");
    assert(manages == 1 && manage_action == PXA_HOST_APP_ACTION_CLEAR_DATA);
    notify(PXA_APPS_COMPLETED, operation);
    redraw();

    press(parent, "Uninstall");
    ++epoch;
    notify(PXA_APPS_CATALOG, 0);
    press(parent, "Confirm");
    assert(manages == 1);
    redraw();
    assert(label(parent, "Apps") && !label(parent, "Confirm"));

    press(parent, "App 5  (Enabled)");
    redraw();
    lv_obj_t *other_screen = lv_obj_create(NULL);
    lv_screen_load(other_screen);
    assert(!pxa_embed_manager_back());
    lv_screen_load(screen);
    lv_obj_delete(other_screen);

    press(parent, "Permissions");
    redraw();
    assert(permission_queries == 2);
    press(parent, "Next");
    redraw();
    assert(permission_queries == 2);
    lv_obj_t *toggle = find(parent, &lv_switch_class, NULL);
    assert(toggle);
    lv_obj_set_state(toggle, LV_STATE_CHECKED, true);
    (void)lv_obj_send_event(toggle, LV_EVENT_VALUE_CHANGED, NULL);
    assert(writes == 1 && permission_index == 3);
    granted = true;
    notify(PXA_APPS_COMPLETED, operation);
    redraw();
    assert(permission_queries == 3);

    ++revision;
    notify(PXA_APPS_CATALOG, 0);
    toggle = find(parent, &lv_switch_class, NULL);
    assert(toggle);
    lv_obj_set_state(toggle, LV_STATE_CHECKED, false);
    (void)lv_obj_send_event(toggle, LV_EVENT_VALUE_CHANGED, NULL);
    assert(writes == 1);
    redraw();
    assert(label(parent, "Apps") && !find(parent, &lv_switch_class, NULL));

    const unsigned queries_before_delete = queries;
    notify(PXA_APPS_CATALOG, 0);
    lv_obj_delete(parent);
    redraw();
    assert(!listener && unsubscribes == 1 && queries == queries_before_delete);
    assert(!pxa_embed_manager_back());

    parent = lv_obj_create(screen);
    lv_obj_set_size(parent, 320, 240);
    assert(pxa_embed_manager_mount(parent) == PXA_STATUS_OK);
    press(parent, "Next");
    redraw();
    press(parent, "App 5  (Enabled)");
    redraw();
    delete_on_launch = parent;
    press(parent, "Open");
    assert(launches == 2 && !listener && unsubscribes == 2);
    redraw();

    lv_display_delete(display);
    lv_group_delete(group);
    lv_deinit();
    return 0;
}

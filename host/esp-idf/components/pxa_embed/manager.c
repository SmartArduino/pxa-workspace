// SPDX-License-Identifier: Apache-2.0
#include "internal.h"
#include <stdlib.h>
#include <string.h>

enum { APPS_PER_PAGE = 4, PERMISSIONS_PER_PAGE = 3 };

typedef enum { APP_LIST, APP_DETAILS, APP_PERMISSIONS } manager_page_t;
typedef enum { NO_FOCUS, COMMAND_FOCUS, APP_FOCUS, PERMISSION_FOCUS } manager_focus_t;

typedef struct {
    int32_t scroll;
    manager_focus_t focus;
    size_t control;
} manager_position_t;

typedef enum {
    BACK, PICK_FILE, PREVIOUS, NEXT, OPEN, STOP, PERMISSIONS,
    ENABLE, DISABLE, ARCHIVE, CLEAR_DATA, UNINSTALL, CANCEL, CONFIRM,
} manager_command_t;

typedef struct {
    lv_obj_t *root, *toolbar, *content, *pager, *status, *confirmation;
    lv_timer_t *redraw;
    uint32_t subscription;
    bool subscribed, catalog_dirty, permissions_dirty, reset_scroll;
    bool restore_focus;
    pxa_operation_id_t pending;
    bool pending_permission;
    pxa_status_t catalog_status;
    manager_page_t page;
    manager_position_t positions[APP_PERMISSIONS + 1];
    size_t offset, count, total;
    uint64_t catalog_version;
    pxa_host_package_info_t rows[APPS_PER_PAGE];
    char identity[PXA_HOST_PACKAGE_ID_MAX];
    uint64_t mount_epoch, metadata_revision;
    char focus_identity[PXA_HOST_PACKAGE_ID_MAX];
    uint64_t focus_epoch, focus_revision;
    size_t permission_offset, permission_count;
    pxa_host_app_permission_t *permissions;
    bool permissions_unavailable, permissions_truncated;
    pxa_host_app_action_t confirmed_action;
} manager_t;

static manager_t *manager;

static void dispatch(lv_event_t *event);

static void redraw_soon(manager_t *view)
{
    lv_timer_resume(view->redraw);
    lv_timer_ready(view->redraw);
}

static lv_obj_t *container(lv_obj_t *parent, lv_flex_flow_t flow)
{
    lv_obj_t *obj = lv_obj_create(parent);
    if (!obj) return NULL;
    lv_obj_remove_style_all(obj);
    lv_obj_set_width(obj, LV_PCT(100));
    lv_obj_set_height(obj, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(obj, flow);
    lv_obj_set_style_pad_row(obj, 4, 0);
    lv_obj_set_style_pad_column(obj, 6, 0);
    lv_obj_set_scrollable(obj, false);
    return obj;
}

static lv_obj_t *button(lv_obj_t *parent, const char *text)
{
    lv_obj_t *obj = lv_button_create(parent);
    lv_obj_set_height(obj, 32);
    lv_obj_set_style_pad_hor(obj, 8, 0);
    lv_obj_t *label = lv_label_create(obj);
    lv_label_set_text(label, text);
    lv_obj_center(label);
    return obj;
}

static lv_obj_t *command_button(manager_t *view, lv_obj_t *parent, const char *text,
                                manager_command_t command, bool enabled)
{
    lv_obj_t *obj = button(parent, text);
    lv_obj_set_user_data(obj, (void *)(uintptr_t)command);
    lv_obj_set_disabled(obj, !enabled);
    lv_obj_add_event_cb(obj, dispatch, LV_EVENT_CLICKED, view);
    return obj;
}

static void message(lv_obj_t *parent, const char *text)
{
    lv_obj_t *label = lv_label_create(parent);
    lv_obj_set_width(label, LV_PCT(100));
    lv_label_set_text(label, text);
}

static const pxa_host_package_info_t *selected(const manager_t *view)
{
    for (size_t i = 0; i < view->count; ++i) {
        const pxa_host_package_info_t *row = &view->rows[i];
        if (row->mount_epoch == view->mount_epoch &&
            row->metadata_revision == view->metadata_revision &&
            strcmp(row->id, view->identity) == 0) return row;
    }
    return NULL;
}

static const char *app_name(const pxa_host_package_info_t *app)
{
    return app->name[0] ? app->name : app->app_id;
}

static const char *app_state(const pxa_host_package_info_t *app)
{
    if (app->ambiguous) return "Unavailable";
    if (app->active) return "Running";
    if (app->archived) return "Archived";
    if (!app->installed) return app->staged ? "Staged" : "Unavailable";
    return app->enabled ? "Enabled" : "Disabled";
}

static bool active_visible(const manager_t *view)
{
    return lv_obj_get_screen(view->root) ==
           lv_display_get_screen_active(lv_obj_get_display(view->root)) &&
           lv_obj_is_visible(view->root);
}

static void remember_position(manager_t *view)
{
    if (view->reset_scroll || view->confirmation) return;
    manager_position_t *position = &view->positions[view->page];
    position->scroll = lv_obj_get_scroll_y(view->content);
    lv_group_t *group = lv_group_get_default();
    lv_obj_t *focused = group ? lv_group_get_focused(group) : NULL;
    lv_obj_t *parent = focused ? lv_obj_get_parent(focused) : NULL;
    position->focus = NO_FOCUS;
    if (focused && (parent == view->toolbar || parent == view->pager ||
                    parent == view->content) && lv_obj_check_type(focused, &lv_button_class)) {
        position->control = (uintptr_t)lv_obj_get_user_data(focused);
        position->focus = COMMAND_FOCUS;
        if (parent == view->content && view->page == APP_LIST &&
            position->control < view->count) {
            const pxa_host_package_info_t *row = &view->rows[position->control];
            position->focus = APP_FOCUS;
            memcpy(view->focus_identity, row->id, sizeof(view->focus_identity));
            view->focus_epoch = row->mount_epoch;
            view->focus_revision = row->metadata_revision;
        }
    } else if (focused && parent && lv_obj_get_parent(parent) == view->content &&
               view->page == APP_PERMISSIONS && lv_obj_check_type(focused, &lv_switch_class)) {
        position->focus = PERMISSION_FOCUS;
        position->control = (uintptr_t)lv_obj_get_user_data(focused);
    }
    view->restore_focus = position->focus != NO_FOCUS;
}

static void restore_position(manager_t *view)
{
    const manager_position_t *position = &view->positions[view->page];
    const uint32_t subscription = view->subscription;
    const int32_t scroll = position->scroll;
    lv_group_t *group = lv_group_get_default();
    if (view->restore_focus && group && active_visible(view)) {
        lv_obj_t *target = NULL, *fallback = NULL;
        lv_obj_t *panels[] = {view->content, view->toolbar, view->pager};
        for (size_t p = 0; p < sizeof(panels) / sizeof(panels[0]); ++p) {
            lv_obj_t *panel = panels[p];
            for (uint32_t i = 0; i < lv_obj_get_child_count(panel); ++i) {
                lv_obj_t *obj = lv_obj_get_child(panel, i);
                const bool app_row = p == 0 && view->page == APP_LIST &&
                                     lv_obj_check_type(obj, &lv_button_class);
                if (p == 0 && view->page == APP_PERMISSIONS) obj = lv_obj_get_child(obj, 1);
                if (!obj || lv_obj_get_group(obj) != group || lv_obj_has_state(obj, LV_STATE_DISABLED))
                    continue;
                if (!fallback) fallback = obj;
                const size_t control = (uintptr_t)lv_obj_get_user_data(obj);
                if (app_row && position->focus == APP_FOCUS && control < view->count) {
                    const pxa_host_package_info_t *row = &view->rows[control];
                    if (view->focus_epoch == row->mount_epoch &&
                        view->focus_revision == row->metadata_revision &&
                        !strcmp(view->focus_identity, row->id)) target = obj;
                } else if (!app_row && control == position->control &&
                           position->focus == (lv_obj_check_type(obj, &lv_switch_class) ?
                                                PERMISSION_FOCUS : COMMAND_FOCUS)) {
                    target = obj;
                }
            }
        }
        if (target || fallback) lv_group_focus_obj(target ? target : fallback);
    }
    if (manager && manager->subscription == subscription)
        lv_obj_scroll_to_y(manager->content, scroll, LV_ANIM_OFF);
}

static void close_confirmation(manager_t *view)
{
    if (!view->confirmation) return;
    lv_obj_t *obj = view->confirmation;
    view->confirmation = NULL;
    lv_obj_delete(obj);
}

static void set_page(manager_t *view, manager_page_t page)
{
    view->page = page;
    if (page != APP_PERMISSIONS) {
        free(view->permissions);
        view->permissions = NULL;
        view->permission_count = 0;
        view->permission_offset = 0;
    } else {
        view->permissions_dirty = true;
    }
    if (page == APP_LIST) view->identity[0] = '\0';
    view->reset_scroll = true;
    redraw_soon(view);
}

static void read_catalog(manager_t *view)
{
    view->catalog_dirty = false;
    view->count = 0;
    view->total = 0;
    const uint64_t expected = view->page == APP_LIST && view->offset ? view->catalog_version : 0;
    uint64_t version = 0;
    view->catalog_status = pxa_apps_query_versioned(view->offset, view->rows, APPS_PER_PAGE,
                                                   &view->count, &view->total, expected, &version);
    if (view->catalog_status == PXA_STATUS_BAD_STATE && expected && version) {
        view->offset = 0;
        view->positions[APP_LIST].scroll = 0;
        view->catalog_status = pxa_apps_query_versioned(0, view->rows, APPS_PER_PAGE,
                                                       &view->count, &view->total, 0, &version);
    }
    view->catalog_version = version;
    if (view->catalog_status != PXA_STATUS_OK) {
        view->count = 0;
        return;
    }
    if (view->total == 0) {
        view->offset = 0;
    } else if (view->offset >= view->total) {
        view->offset = ((view->total - 1) / APPS_PER_PAGE) * APPS_PER_PAGE;
        view->catalog_status = pxa_apps_query_versioned(view->offset, view->rows, APPS_PER_PAGE,
          &view->count, &view->total, view->catalog_version, &version);
        view->catalog_version = version;
        if (view->catalog_status != PXA_STATUS_OK) view->count = 0;
    }
}

static void read_permissions(manager_t *view, const pxa_host_package_info_t *app)
{
    view->permissions_dirty = false;
    view->permissions_unavailable = false;
    view->permissions_truncated = false;
    view->permission_count = 0;
    free(view->permissions);
    view->permissions = NULL;

    size_t capacity = app->permission_count;
    if (!capacity) return;
    // The catalog count saturates at 255. Read one extra entry to detect it.
    if (capacity == UINT8_MAX) ++capacity;
    view->permissions = malloc(capacity * sizeof(*view->permissions));
    if (!view->permissions) {
        view->permissions_unavailable = true;
        return;
    }
    view->permission_count = pxa_host_list_app_permissions(
        app->id, view->permissions, capacity);
    view->permissions_unavailable = view->permission_count == 0;
    if (view->permission_count > UINT8_MAX) {
        view->permission_count = UINT8_MAX;
        view->permissions_truncated = true;
    }
    if (view->permission_offset >= view->permission_count) view->permission_offset = 0;
}

static void select_row(lv_event_t *event)
{
    manager_t *view = lv_event_get_user_data(event);
    const size_t index = (uintptr_t)lv_obj_get_user_data(lv_event_get_current_target(event));
    if (view->catalog_dirty || view->page != APP_LIST || index >= view->count) return;
    remember_position(view);
    const pxa_host_package_info_t *row = &view->rows[index];
    memcpy(view->identity, row->id, sizeof(view->identity));
    view->mount_epoch = row->mount_epoch;
    view->metadata_revision = row->metadata_revision;
    view->positions[APP_DETAILS] = (manager_position_t){0};
    view->positions[APP_PERMISSIONS] = (manager_position_t){0};
    set_page(view, APP_DETAILS);
}

static void render_apps(manager_t *view)
{
    if (view->catalog_status == PXA_STATUS_WOULD_BLOCK) {
        message(view->content, "Loading apps...");
        return;
    }
    if (view->catalog_status != PXA_STATUS_OK) {
        message(view->content, "App catalog unavailable");
        return;
    }
    if (!view->total) message(view->content, "No apps");
    for (size_t i = 0; i < view->count; ++i) {
        const pxa_host_package_info_t *app = &view->rows[i];
        lv_obj_t *row = lv_button_create(view->content);
        lv_obj_set_size(row, LV_PCT(100), 34);
        lv_obj_set_style_pad_hor(row, 8, 0);
        lv_obj_set_disabled(row, app->ambiguous);
        lv_obj_set_user_data(row, (void *)(uintptr_t)i);
        lv_obj_add_event_cb(row, select_row, LV_EVENT_CLICKED, view);
        lv_obj_t *label = lv_label_create(row);
        lv_obj_set_width(label, LV_PCT(100));
        lv_label_set_long_mode(label, LV_LABEL_LONG_DOT);
        lv_label_set_text_fmt(label, "%s  (%s)", app_name(app), app_state(app));
        lv_obj_align(label, LV_ALIGN_LEFT_MID, 0, 0);
    }
}

static void render_details(manager_t *view, const pxa_host_package_info_t *app)
{
    message(view->content, app_state(app));
    if (app->ambiguous) return;
    const bool ready = !view->pending;
    if (app->active) {
        command_button(view, view->content, "Stop", STOP, ready);
    } else if (app->installed && app->enabled) {
        command_button(view, view->content, "Open", OPEN, ready);
    }
    if (app->installed) {
        command_button(view, view->content, "Permissions", PERMISSIONS, ready);
        command_button(view, view->content, app->enabled ? "Disable" : "Enable",
                       app->enabled ? DISABLE : ENABLE, ready && !app->active);
        if (!app->built_in) {
            command_button(view, view->content, "Archive", ARCHIVE, ready && !app->active);
        }
    }
    if (app->has_private_data) {
        command_button(view, view->content, "Clear data", CLEAR_DATA, ready && !app->active);
    }
    if (!app->built_in && (app->installed || app->archived || app->staged)) {
        command_button(view, view->content, "Uninstall", UNINSTALL, ready);
    }
}

static void submitted(uint32_t subscription, pxa_status_t status, pxa_operation_id_t id,
                      bool permission)
{
    // A foreground callback can replace or delete the product's screen.
    manager_t *view = manager;
    if (!view || view->subscription != subscription) return;
    if (status == PXA_STATUS_OK) {
        view->pending = id;
        view->pending_permission = permission;
        lv_label_set_text(view->status, "Working...");
    } else {
        lv_label_set_text_fmt(view->status, "Request failed (%ld)", (long)status);
    }
    redraw_soon(view);
}

static void change_permission(lv_event_t *event)
{
    manager_t *view = lv_event_get_user_data(event);
    lv_obj_t *toggle = lv_event_get_current_target(event);
    const size_t index = (uintptr_t)lv_obj_get_user_data(toggle);
    if (index >= view->permission_count) return;
    const bool requested = lv_obj_has_state(toggle, LV_STATE_CHECKED);
    const bool granted = view->permissions[index].granted;
    lv_obj_set_state(toggle, LV_STATE_CHECKED, granted);
    if (view->catalog_dirty || view->permissions_dirty || view->pending || view->reset_scroll ||
        view->page != APP_PERMISSIONS || requested == granted) return;
    const uint32_t subscription = view->subscription;
    pxa_operation_id_t id = 0;
    pxa_status_t status = pxa_apps_manage_snapshot(selected(view), PXA_HOST_APP_ACTION_ENABLE,
                                                    &index, requested, &id);
    submitted(subscription, status, id, true);
}

static void render_permissions(manager_t *view, const pxa_host_package_info_t *app)
{
    if (view->permissions_unavailable) {
        message(view->content, "Permissions unavailable");
        return;
    }
    if (!view->permission_count) message(view->content, "No declared permissions");
    if (view->permissions_truncated && !view->permission_offset)
        message(view->content, "First 255 permissions shown");
    const size_t end = LV_MIN(view->permission_count, view->permission_offset + PERMISSIONS_PER_PAGE);
    for (size_t i = view->permission_offset; i < end; ++i) {
        const pxa_host_app_permission_t *permission = &view->permissions[i];
        lv_obj_t *row = container(view->content, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_t *name = lv_label_create(row);
        lv_obj_set_flex_grow(name, 1);
        lv_label_set_text_fmt(name, "%s (%s)%s%s", permission->name,
                              permission->required ? "Required" : "Optional",
                              permission->scope[0] ? "\n" : "",
                              permission->scope);
        lv_obj_t *toggle = lv_switch_create(row);
        lv_obj_set_size(toggle, 42, 24);
        lv_obj_set_state(toggle, LV_STATE_CHECKED, permission->granted);
        lv_obj_set_disabled(toggle, view->pending != 0 || app->active);
        lv_obj_set_user_data(toggle, (void *)(uintptr_t)i);
        lv_obj_add_event_cb(toggle, change_permission, LV_EVENT_VALUE_CHANGED, view);
    }
}

static void render_pager(manager_t *view, size_t offset, size_t total, size_t page_size)
{
    if (total <= page_size) return;
    command_button(view, view->pager, "Prev", PREVIOUS, offset != 0);
    lv_obj_t *label = lv_label_create(view->pager);
    lv_label_set_text_fmt(label, "%u / %u", (unsigned)(offset / page_size + 1),
                          (unsigned)((total - 1) / page_size + 1));
    command_button(view, view->pager, "Next", NEXT, total - offset > page_size);
}

static void redraw(lv_timer_t *timer)
{
    manager_t *view = lv_timer_get_user_data(timer);
    lv_timer_pause(timer);
    remember_position(view);
    if (view->catalog_dirty && view->confirmation) {
        const uint32_t subscription = view->subscription;
        close_confirmation(view);
        if (!manager || manager->subscription != subscription) return;
    }
    if (view->catalog_dirty) read_catalog(view);
    const pxa_host_package_info_t *app = selected(view);
    if (view->page != APP_LIST && (!app || app->ambiguous ||
        (view->page == APP_PERMISSIONS && !app->installed))) {
        set_page(view, app && !app->ambiguous ? APP_DETAILS : APP_LIST);
        lv_timer_pause(timer);
    }
    view->reset_scroll = false;
    lv_obj_clean(view->toolbar);
    lv_obj_clean(view->content);
    lv_obj_clean(view->pager);
    if (view->page != APP_LIST)
        command_button(view, view->toolbar, "Back", BACK, true);
    lv_obj_t *title = lv_label_create(view->toolbar);
    lv_obj_set_flex_grow(title, 1);
    lv_label_set_long_mode(title, LV_LABEL_LONG_DOT);
    lv_label_set_text(title, view->page == APP_LIST ? "Apps" :
                      view->page == APP_DETAILS ? app_name(app) : "Permissions");

    if (view->page == APP_LIST) {
        if (pxa_embed_can_select_file())
            command_button(view, view->toolbar, "Install", PICK_FILE,
                           !view->pending && view->catalog_status == PXA_STATUS_OK);
        render_apps(view);
        if (view->catalog_status == PXA_STATUS_OK)
            render_pager(view, view->offset, view->total, APPS_PER_PAGE);
    } else if (view->page == APP_DETAILS) {
        render_details(view, app);
    } else {
        if (view->permissions_dirty) read_permissions(view, app);
        render_permissions(view, app);
        render_pager(view, view->permission_offset, view->permission_count, PERMISSIONS_PER_PAGE);
    }
    lv_obj_update_layout(view->content);
    restore_position(view);
}

static void catalog_event(void *context, const pxa_apps_event_t *event)
{
    manager_t *view = context;
    if (event->type == PXA_APPS_COMPLETED) {
        if (!view->pending || event->operation != view->pending) return;
        view->pending = 0;
        if (event->status == PXA_STATUS_OK) {
            lv_label_set_text(view->status, "Completed");
        } else {
            lv_label_set_text_fmt(view->status, "Request failed (%ld)", (long)event->status);
        }
        if (view->pending_permission) view->permissions_dirty = true;
    }
    if (event->type == PXA_APPS_CATALOG) view->permissions_dirty = true;
    view->catalog_dirty = true;
    redraw_soon(view);
}

static void ask(manager_t *view, pxa_host_app_action_t action, const char *text)
{
    remember_position(view);
    view->confirmed_action = action;
    view->confirmation = lv_obj_create(view->root);
    lv_obj_remove_style_all(view->confirmation);
    lv_obj_set_size(view->confirmation, LV_PCT(100), LV_PCT(100));
    lv_obj_set_floating(view->confirmation, true);
    lv_obj_set_scrollable(view->confirmation, false);
    lv_obj_set_clickable(view->confirmation, true);
    lv_obj_set_style_bg_color(view->confirmation, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(view->confirmation, LV_OPA_50, 0);

    lv_obj_t *panel = lv_obj_create(view->confirmation);
    lv_obj_set_size(panel, LV_PCT(90), LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(panel, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_all(panel, 10, 0);
    lv_obj_set_style_pad_row(panel, 8, 0);
    lv_obj_set_scrollable(panel, false);
    lv_obj_center(panel);

    message(panel, text);
    lv_obj_t *buttons = container(panel, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(buttons, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_t *cancel = command_button(view, buttons, "Cancel", CANCEL, true);
    command_button(view, buttons, "Confirm", CONFIRM, true);
    if (view->restore_focus && lv_obj_get_group(cancel)) lv_group_focus_obj(cancel);
}

static void change_offset(manager_t *view, bool next)
{
    const bool permissions = view->page == APP_PERMISSIONS;
    if (view->page == APP_DETAILS || (permissions && view->permissions_dirty)) return;
    size_t *offset = permissions ? &view->permission_offset : &view->offset;
    const size_t total = permissions ? view->permission_count : view->total;
    const size_t step = permissions ? PERMISSIONS_PER_PAGE : APPS_PER_PAGE;
    if (next ? *offset >= total || total - *offset <= step : *offset < step) return;
    remember_position(view);
    view->positions[view->page].scroll = 0;
    *offset = next ? *offset + step : *offset - step;
    if (!permissions) view->catalog_dirty = true;
    view->reset_scroll = true;
    redraw_soon(view);
}

static bool go_back(manager_t *view)
{
    if (view->confirmation) {
        const uint32_t subscription = view->subscription;
        close_confirmation(view);
        if (manager && manager->subscription == subscription) restore_position(manager);
    } else if (view->page == APP_PERMISSIONS) {
        remember_position(view);
        set_page(view, APP_DETAILS);
    } else if (view->page == APP_DETAILS) {
        remember_position(view);
        set_page(view, APP_LIST);
    } else {
        return false;
    }
    return true;
}

static void dispatch(lv_event_t *event)
{
    manager_t *view = lv_event_get_user_data(event);
    const manager_command_t command = (uintptr_t)lv_obj_get_user_data(lv_event_get_current_target(event));
    if (command == BACK || command == CANCEL) {
        (void)go_back(view);
        return;
    }
    if (view->catalog_dirty || view->reset_scroll ||
        (view->confirmation && command != CONFIRM)) return;
    if (command == PREVIOUS || command == NEXT) {
        change_offset(view, command == NEXT);
        return;
    }
    if (view->pending) return;
    if (command == PICK_FILE) {
        if (view->page == APP_LIST && view->catalog_status == PXA_STATUS_OK)
            pxa_embed_select_file();
        return;
    }
    const pxa_host_package_info_t *app = selected(view);
    if (view->page != APP_DETAILS || !app) return;

    const uint32_t subscription = view->subscription;
    pxa_operation_id_t id = 0;
    pxa_status_t status;
    switch (command) {
    case OPEN:
        status = pxa_apps_launch_snapshot(app, &id);
        break;
    case STOP:
        status = pxa_apps_stop_snapshot(app, &id);
        break;
    case PERMISSIONS:
        remember_position(view);
        set_page(view, APP_PERMISSIONS);
        return;
    case ENABLE:
    case DISABLE:
        status = pxa_apps_manage_snapshot(app,
            command == ENABLE ? PXA_HOST_APP_ACTION_ENABLE : PXA_HOST_APP_ACTION_DISABLE, NULL, false, &id);
        break;
    case ARCHIVE:
        ask(view, PXA_HOST_APP_ACTION_ARCHIVE, "Archive this app and keep its data?");
        return;
    case CLEAR_DATA:
        ask(view, PXA_HOST_APP_ACTION_CLEAR_DATA, "Permanently clear this app's private data?");
        return;
    case UNINSTALL:
        ask(view, PXA_HOST_APP_ACTION_UNINSTALL, app->active ?
            "Stop and uninstall this app? Its private data will be removed." :
            "Uninstall this app and remove its private data?");
        return;
    case CONFIRM: {
        if (!view->confirmation) return;
        const pxa_host_app_action_t action = view->confirmed_action;
        pxa_host_package_info_t snapshot = *app;
        close_confirmation(view);
        if (!manager || manager->subscription != subscription) return;
        status = pxa_apps_manage_snapshot(&snapshot, action, NULL, false, &id);
        break;
    }
    default:
        return;
    }
    submitted(subscription, status, id, false);
}

static void manager_deleted(lv_event_t *event)
{
    manager_t *view = lv_event_get_user_data(event);
    if (lv_event_get_target(event) != view->root) return;
    if (manager == view) manager = NULL;
    if (view->subscribed) pxa_apps_unsubscribe(view->subscription);
    lv_timer_delete(view->redraw);
    free(view->permissions);
    free(view);
}

pxa_status_t pxa_embed_manager_mount(lv_obj_t *parent)
{
    if (!parent) return PXA_STATUS_INVALID_ARGUMENT;
    if (manager) return lv_obj_get_parent(manager->root) == parent ? PXA_STATUS_OK : PXA_STATUS_BUSY;
    manager_t *view = calloc(1, sizeof(*view));
    if (!view) return PXA_STATUS_RESOURCE_LIMIT;
    view->redraw = lv_timer_create(redraw, 1, view);
    if (!view->redraw) {
        free(view);
        return PXA_STATUS_RESOURCE_LIMIT;
    }
    lv_timer_pause(view->redraw);
    view->root = container(parent, LV_FLEX_FLOW_COLUMN);
    if (!view->root) {
        lv_timer_delete(view->redraw);
        free(view);
        return PXA_STATUS_RESOURCE_LIMIT;
    }
    lv_obj_set_size(view->root, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_pad_all(view->root, 6, 0);
    lv_obj_add_event_cb(view->root, manager_deleted, LV_EVENT_DELETE, view);
    view->toolbar = container(view->root, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(view->toolbar, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    view->content = container(view->root, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_grow(view->content, 1);
    lv_obj_set_scrollable(view->content, true);
    lv_obj_set_scroll_dir(view->content, LV_DIR_VER);
    view->pager = container(view->root, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(view->pager, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    view->status = lv_label_create(view->root);
    lv_label_set_text(view->status, "");

    pxa_status_t status = pxa_apps_subscribe(catalog_event, view, &view->subscription);
    if (status != PXA_STATUS_OK) {
        lv_obj_delete(view->root);
        return status;
    }
    view->subscribed = true;
    manager = view;
    view->catalog_dirty = true;
    redraw(view->redraw);
    return PXA_STATUS_OK;
}

bool pxa_embed_manager_back(void)
{
    if (!manager || !active_visible(manager)) return false;
    return go_back(manager);
}

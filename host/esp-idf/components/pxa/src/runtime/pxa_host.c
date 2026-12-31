#include "sdkconfig.h"

#if defined(ESP_PLATFORM) && CONFIG_PXA_ENABLED

#include <stdatomic.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pxa/pxa_host.h"
#include "pxa/pxa_debug_install.h"
#include "pxa/package_icon.h"

#include "esp_log.h"
#include "freertos/FreeRTOS.h"

#include "pxa_esp_host.h"
#include "pxa_esp_store_cache.h"
#include "pxa_esp_ime.h"
#include "pxa_esp_package_icon.h"
#include "pxa_esp_package_store.h"
#include "pxa_esp_installations.h"
#include "pxa_esp_resource_memory.h"
#include "pxa_esp_ui_shell.h"

#define PXA_HOST_TAG "PxaHost"

static bool g_host_ready;
static pxa_status_t g_catalog_status = PXA_STATUS_UNAVAILABLE;
bool pxa_host_runtime_info(pxa_host_runtime_info_t *info) {
    return g_host_ready && pxa_esp_host_runtime_info(info);
}
static bool g_window_insets_valid;
static pxa_window_insets_t g_safe_insets;
static pxa_window_insets_t g_system_bar_insets;
static pxa_host_catalog_changed_fn g_catalog_changed_callback;
static void *g_catalog_changed_context;
static pxa_host_launch_request_fn g_launch_request_callback;
static void *g_launch_request_context;
static portMUX_TYPE g_callback_lock = portMUX_INITIALIZER_UNLOCKED;

typedef struct { pxa_host_input_method_info_t *items; size_t capacity, count; } ime_list_t;
static bool copy_input_method(const pxa_esp_package_record_t *record, void *context) {
    ime_list_t *list=context;
    if (record->installed && record->enabled && record->input_method) {
        if (list->items && list->count < list->capacity) {
            pxa_host_input_method_info_t *item=&list->items[list->count];
            snprintf(item->identity,sizeof(item->identity),"%s",record->id);
            snprintf(item->name,sizeof(item->name),"%.*s",(int)sizeof(item->name)-1,record->name);
        }
        ++list->count;
    }
    return true;
}
size_t pxa_host_list_input_methods(pxa_host_input_method_info_t *methods, size_t capacity) {
    ime_list_t list={methods,capacity,0};
    pxa_esp_package_store_visit(PXA_ESP_PACKAGE_VIEW_MANAGED,copy_input_method,&list);
    return methods && list.count>capacity ? capacity : list.count;
}
void pxa_host_input_method_timing(pxa_host_input_method_timing_t *output) { pxa_esp_ime_timing(output); }
bool pxa_host_input_method_preferences(pxa_ime_preferences_t *preferences,bool save) { return pxa_esp_ime_preferences(preferences,save); }
bool pxa_host_select_input_method(const char *identity) { return pxa_esp_ime_select(identity); }
bool pxa_host_selected_input_method(char *identity,size_t capacity) { return pxa_esp_ime_selected(identity,capacity); }
bool pxa_host_input_method_managed(void *textarea) { return pxa_esp_ime_managed(textarea); }
bool pxa_host_focus_input_method(void *textarea) {
    pxa_esp_ime_editor_focus(NULL,textarea,true); return pxa_esp_ime_managed(textarea);
}
void *pxa_host_input_method_navigation_root(void) { return pxa_esp_ime_navigation_root(); }
bool pxa_host_dismiss_input_method(void) { return pxa_esp_ime_dismiss(); }

static bool format_identity_key(
    const uint8_t publisher_root[PXA_HOST_PUBLISHER_ROOT_BYTES],
    const char *app_id, char output[PXA_HOST_PACKAGE_ID_MAX]) {
    static const char digits[] = "0123456789abcdef";
    size_t app_id_size;
    size_t offset = 0;
    size_t index;
    if (publisher_root == NULL || app_id == NULL || output == NULL)
        return false;
    app_id_size = strlen(app_id);
    if (app_id_size == 0 || app_id_size >= PXA_HOST_APP_ID_MAX ||
        PXA_HOST_PUBLISHER_ROOT_BYTES * 2u + 1u + app_id_size + 1u >
            PXA_HOST_PACKAGE_ID_MAX) {
        return false;
    }
    for (index = 0; index < PXA_HOST_PUBLISHER_ROOT_BYTES; ++index) {
        output[offset++] = digits[publisher_root[index] >> 4];
        output[offset++] = digits[publisher_root[index] & 0x0fu];
    }
    output[offset++] = ':';
    memcpy(output + offset, app_id, app_id_size + 1u);
    return true;
}

static bool resolve_package(
    const char *identity_key,
    uint8_t publisher_root[PXA_HOST_PUBLISHER_ROOT_BYTES],
    char *canonical, size_t canonical_capacity,
    char *app_id, size_t app_id_capacity) {
    return pxa_esp_package_store_resolve_identity(identity_key,publisher_root,
        canonical,canonical_capacity,app_id,app_id_capacity)==PXA_STATUS_OK;
}

static void notify_catalog_changed(void) {
    pxa_host_catalog_changed_fn callback;
    void *context;
    pxa_esp_ui_shell_refresh_apps();
    portENTER_CRITICAL(&g_callback_lock);
    callback = g_catalog_changed_callback;
    context = g_catalog_changed_context;
    portEXIT_CRITICAL(&g_callback_lock);
    if (callback != NULL) callback(context);
}

static void package_store_synced(void *context) {
    (void)context;
    notify_catalog_changed();
}
void pxa_host_notify_catalog_changed(void) { notify_catalog_changed(); }

void pxa_host_catalog_bootstrapped(bool success) {
    if (success)
        pxa_esp_package_store_set_sync_callback(package_store_synced, NULL);
    __atomic_store_n(&g_catalog_status,
        success ? PXA_STATUS_OK : PXA_STATUS_UNAVAILABLE, __ATOMIC_RELEASE);
    /* Also wake managers that are waiting for initial discovery to finish. */
    notify_catalog_changed();
}

pxa_status_t pxa_host_package_catalog_status(void) {
    return __atomic_load_n(&g_catalog_status, __ATOMIC_ACQUIRE);
}

bool pxa_host_initialize(void) {
    return pxa_host_initialize_with_ui_parent(NULL);
}

bool pxa_host_initialize_with_ui_parent(void *parent) {
    static void *ui_parent;
    bool publish_insets;
    pxa_window_insets_t safe_insets;
    pxa_window_insets_t system_bar_insets;
    if (g_host_ready) return parent == ui_parent;
    g_host_ready = pxa_esp_host_initialize(parent);
    if (g_host_ready) ui_parent = parent;
    if (!g_host_ready) {
        ESP_LOGE(PXA_HOST_TAG, "PXA component runtime initialization failed");
    } else {
        portENTER_CRITICAL(&g_callback_lock);
        publish_insets = g_window_insets_valid;
        safe_insets = g_safe_insets;
        system_bar_insets = g_system_bar_insets;
        portEXIT_CRITICAL(&g_callback_lock);
        if (publish_insets) {
            (void)pxa_esp_host_set_window_insets(&safe_insets,
                                                 &system_bar_insets);
        }
        pxa_debug_install_bind();
        __atomic_store_n(&g_catalog_status, PXA_STATUS_WOULD_BLOCK, __ATOMIC_RELEASE);
    }
    return g_host_ready;
}

bool pxa_host_start_runtime(void) {
    return g_host_ready && pxa_esp_host_start_runtime();
}

bool pxa_host_scan_packages(void) {
    bool success;
    if (!g_host_ready) return false;
    success = pxa_esp_host_refresh_inbox();
    if (success) notify_catalog_changed();
    pxa_esp_host_sync_builtins();
    return success;
}

bool pxa_host_refresh_inbox(void) {
    bool success;
    if (!g_host_ready) return false;
    success = pxa_esp_host_refresh_inbox();
    if (success) notify_catalog_changed();
    return success;
}

bool pxa_host_stage_package_file(const char *source_path) {
    bool success;
    if (!g_host_ready || source_path == NULL || source_path[0] == '\0') {
        return false;
    }
    success = pxa_esp_host_stage_package_file(source_path);
    if (success) notify_catalog_changed();
    return success;
}

bool pxa_host_install_package_file(const char *source_path) {
    bool success;
    if (!g_host_ready || source_path == NULL || source_path[0] == '\0')
        return false;
    success = pxa_esp_host_install_package_file(source_path);
    if (success) notify_catalog_changed();
    return success;
}
bool pxa_host_request_install_package_file(const char *source_path) {
    return g_host_ready && pxa_esp_host_request_install_package_file(source_path);
}

bool pxa_host_install_package_file_for_identity(const char *source_path,const uint8_t root[32],const char *app_id) {
    if(!g_host_ready || !source_path || !root || !app_id)return false;
    bool success=pxa_esp_package_store_install_file_for_identity(source_path,root,app_id);
    if(success)notify_catalog_changed();
    return success;
}
int32_t pxa_host_install_package_file_on_volume(const char *source,uint64_t epoch) {
    if(!g_host_ready)return PXA_STATUS_UNAVAILABLE;
    pxa_status_t status=pxa_esp_package_store_install_file_on_volume(source,epoch,NULL,NULL);
    if(status==PXA_STATUS_OK)notify_catalog_changed();
    return status;
}
uint64_t pxa_host_package_private_capacity(void) {return pxa_esp_installations_private_initial_bytes();}
int32_t pxa_host_move_package_volume(const char *identity,uint64_t epoch,bool resume) {
    return pxa_host_move_package_volume_with_progress(identity,epoch,resume,NULL,NULL);
}
bool pxa_host_request_move_package(const char *identity) {
    return g_host_ready && pxa_esp_host_request_move_package(identity);
}
bool pxa_host_request_move_resources(const char *identity) {
    return g_host_ready && pxa_esp_host_request_move_resources(identity);
}
int32_t pxa_host_move_package_volume_with_progress(const char *identity,uint64_t epoch,bool resume,
    pxa_host_transfer_progress_fn progress,void *context) {
    if(!g_host_ready)return PXA_STATUS_UNAVAILABLE;
    pxa_status_t status=pxa_esp_package_store_move_volume_with_progress(identity,epoch,resume?1:0,progress,context);
    notify_catalog_changed();return status;
}
int32_t pxa_host_import_cached_package_file(const char *source,const char *owner,char *token,size_t capacity) {
    uint8_t publisher[32];char identity[PXA_HOST_PACKAGE_ID_MAX],app[65];
    if(!g_host_ready)return PXA_STATUS_UNAVAILABLE;
    pxa_status_t status=pxa_esp_package_store_resolve_identity(owner,publisher,identity,sizeof(identity),app,sizeof(app));
    if(status!=PXA_STATUS_OK)return status;
    if(!pxa_esp_package_store_is_enabled(identity))return PXA_STATUS_DENIED;
    return pxa_esp_store_cache_adopt(source,identity,token,capacity);
}

bool pxa_host_publish_package_transfer(const char *app_id) {
    if (!g_host_ready || app_id == NULL) return false;
    bool success = pxa_esp_package_store_publish_transfer(app_id);
    if (success) notify_catalog_changed();
    return success;
}

bool pxa_host_package_transfer_cleanup_pending(void) {
    return g_host_ready && pxa_esp_package_store_transfer_cleanup_pending();
}

void pxa_host_discard_package_transfers(void) {
    if (g_host_ready) pxa_esp_package_store_discard_transfers();
}
int32_t pxa_host_try_discard_package_transfers(void) {
    return g_host_ready?pxa_esp_package_store_try_discard_transfers():PXA_STATUS_OK;
}

size_t pxa_host_package_count(void) {
    if (pxa_host_package_catalog_status() != PXA_STATUS_OK) return 0;
    return pxa_esp_host_package_count();
}

size_t pxa_host_list_packages(pxa_host_package_info_t *packages,
                              size_t capacity) {
    if (pxa_host_package_catalog_status() != PXA_STATUS_OK) return 0;
    return pxa_esp_host_list_packages(packages, capacity, false, NULL, NULL);
}

size_t pxa_host_visit_packages(bool input_methods_only, size_t capacity,
                               pxa_host_package_visitor_fn visit, void *context) {
    if (!visit || !capacity || pxa_host_package_catalog_status() != PXA_STATUS_OK) return 0;
    return pxa_esp_host_list_packages(NULL, capacity, input_methods_only, visit, context);
}

size_t pxa_host_list_input_method_packages(pxa_host_package_info_t *packages,
                                           size_t capacity) {
    if (pxa_host_package_catalog_status() != PXA_STATUS_OK) return 0;
    return pxa_esp_host_list_packages(packages, capacity, true, NULL, NULL);
}

bool pxa_host_resolve_package_metadata(
    const uint8_t publisher_root[PXA_HOST_PUBLISHER_ROOT_BYTES],
    const char *app_id, const char *locale,
    pxa_host_package_metadata_t *metadata) {
    char identity[PXA_HOST_PACKAGE_ID_MAX];
    if (!g_host_ready || locale == NULL || metadata == NULL ||
        !format_identity_key(publisher_root, app_id, identity)) {
        return false;
    }
    return pxa_esp_host_resolve_package_metadata(identity, locale, metadata);
}

bool pxa_host_load_package_icon_path(
    const uint8_t publisher_root[PXA_HOST_PUBLISHER_ROOT_BYTES],
    const char *app_id, const char *icon_path, pxa_host_icon_t *icon) {
    char identity[PXA_HOST_PACKAGE_ID_MAX];
    pxa_esp_package_icon_source_t source;
    if (icon == NULL) return false;
    memset(icon, 0, sizeof(*icon));
    if (!g_host_ready || icon_path == NULL ||
        !format_identity_key(publisher_root, app_id, identity) ||
        !pxa_esp_package_store_icon_source(
            identity, PXA_ESP_PACKAGE_ICON_INSTALLED, &source)) {
        return false;
    }
    if(source.declared_only && strcmp(icon_path,source.relative_path))return false;
    *icon = pxa_esp_package_icon_load(source.root, icon_path);
    return icon->image_dsc != NULL;
}

void pxa_host_set_catalog_changed_callback(
    pxa_host_catalog_changed_fn callback, void *context) {
    portENTER_CRITICAL(&g_callback_lock);
    g_catalog_changed_callback = callback;
    g_catalog_changed_context = context;
    portEXIT_CRITICAL(&g_callback_lock);
}

void pxa_host_set_launch_request_callback(
    pxa_host_launch_request_fn callback, void *context) {
    portENTER_CRITICAL(&g_callback_lock);
    g_launch_request_callback = callback;
    g_launch_request_context = context;
    portEXIT_CRITICAL(&g_callback_lock);
}

bool pxa_host_request_launch(const char *identity_key) {
    pxa_host_launch_request_fn callback;
    void *context;
    uint8_t publisher_root[PXA_HOST_PUBLISHER_ROOT_BYTES];
    char canonical[PXA_HOST_PACKAGE_ID_MAX];
    char app_id[PXA_HOST_APP_ID_MAX];
    if (!g_host_ready || identity_key == NULL || identity_key[0] == '\0')
        return false;
    portENTER_CRITICAL(&g_callback_lock);
    callback = g_launch_request_callback;
    context = g_launch_request_context;
    portEXIT_CRITICAL(&g_callback_lock);
    if (!resolve_package(identity_key, publisher_root, canonical,
                         sizeof(canonical), app_id, sizeof(app_id))) {
        return false;
    }
    if (callback != NULL)
        return callback(context, publisher_root, app_id);
    return pxa_esp_host_launch(canonical);
}

void pxa_host_guest_timers(bool *maintenance, bool *watchdog) {
    if (g_host_ready) pxa_esp_host_guest_timers(maintenance, watchdog);
    else *maintenance = *watchdog = false;
}

pxa_status_t pxa_host_request_stop_status(const char *identity_key) {
    uint8_t publisher_root[PXA_HOST_PUBLISHER_ROOT_BYTES];
    char canonical[PXA_HOST_PACKAGE_ID_MAX];
    char app_id[PXA_HOST_APP_ID_MAX];
    if (!g_host_ready) return PXA_STATUS_UNAVAILABLE;
    const pxa_status_t status = pxa_esp_package_store_resolve_identity(
        identity_key, publisher_root, canonical, sizeof(canonical), app_id, sizeof(app_id));
    if (status != PXA_STATUS_OK) return status;
    return pxa_esp_host_management_stop(canonical);
}

bool pxa_host_request_stop(const char *identity_key) {
    return pxa_host_request_stop_status(identity_key) == PXA_STATUS_OK;
}

bool pxa_host_runtime_launch(const char *identity_key) {
    return g_host_ready && identity_key != NULL && identity_key[0] != '\0' &&
           pxa_esp_host_launch(identity_key);
}

bool pxa_host_runtime_launch_app(
    const uint8_t publisher_root[PXA_HOST_PUBLISHER_ROOT_BYTES],
    const char *app_id) {
    char canonical[PXA_HOST_PACKAGE_ID_MAX];
    return g_host_ready && publisher_root != NULL && app_id != NULL &&
           app_id[0] != '\0' && format_identity_key(publisher_root, app_id,
                                                    canonical) &&
           pxa_esp_host_launch(canonical);
}

bool pxa_host_runtime_back(void) {
    return g_host_ready && pxa_esp_host_back();
}

bool pxa_host_runtime_stop(const char *identity_key) {
    return g_host_ready && pxa_esp_host_stop(identity_key);
}

bool pxa_host_runtime_stop_with_reason(const char *identity_key,
                                       uint64_t host_instance_id,
                                       uint8_t reason) {
    return g_host_ready &&
           pxa_esp_host_stop_with_reason(identity_key, host_instance_id,
                                          reason);
}

bool pxa_host_runtime_is_instance_active(const char *identity_key,
                                          uint64_t host_instance_id) {
    return g_host_ready && pxa_esp_host_is_instance_active(
                               identity_key, host_instance_id);
}

bool pxa_host_runtime_set_app_foreground(const char *identity_key,
                                         uint64_t host_instance_id,
                                         bool foreground) {
    return g_host_ready &&
           pxa_esp_host_set_app_foreground(identity_key, host_instance_id,
                                            foreground);
}

bool pxa_host_set_display_interactive(bool interactive) {
    return g_host_ready && pxa_esp_host_set_display_interactive(interactive);
}

bool pxa_host_prepare_shutdown(uint32_t timeout_ms) {
    return !g_host_ready || pxa_esp_host_prepare_shutdown(timeout_ms);
}

bool pxa_host_active_identity(char *identity, size_t capacity) {
    return g_host_ready && pxa_esp_host_active_identity(identity, capacity);
}

bool pxa_host_deploy_package(const char *identity_key) {
    return pxa_host_deploy_package_detailed(identity_key, NULL);
}

bool pxa_host_deploy_package_detailed(
    const char *identity_key, pxa_host_package_deploy_result_t *result) {
    bool success;
    if (!g_host_ready || identity_key == NULL || identity_key[0] == '\0') {
        if (result != NULL) {
            result->status = identity_key == NULL || identity_key[0] == '\0'
                                 ? -1
                                 : -2;
            snprintf(result->stage, sizeof(result->stage), "%s",
                     "host_unavailable");
        }
        return false;
    }
    success = pxa_esp_host_deploy_package_detailed(identity_key, result);
    if (success) notify_catalog_changed();
    return success;
}

int32_t pxa_host_move_app_data(const char *from,const char *to) {
    return g_host_ready?pxa_esp_host_move_app_data(from,to):PXA_STATUS_UNAVAILABLE;
}
int32_t pxa_host_private_usage_path(const char *identity, char *path, size_t capacity) {
    return g_host_ready ? pxa_esp_package_store_private_usage_path(identity, path, capacity) : PXA_STATUS_UNAVAILABLE;
}

int32_t pxa_host_app_storage_paths(const char *identity,char *private_root,size_t private_capacity,
                                  char *media_relative,size_t media_capacity) {
    return g_host_ready?pxa_esp_package_store_debug_storage_paths(identity,private_root,private_capacity,
        media_relative,media_capacity):PXA_STATUS_UNAVAILABLE;
}
bool pxa_host_manage_app(pxa_host_app_action_t action,
                         const char *identity_key) {
    bool success;
    if (!g_host_ready || identity_key == NULL || identity_key[0] == '\0') {
        return false;
    }
    success = pxa_esp_host_manage_app(action, identity_key);
    if (success || action == PXA_HOST_APP_ACTION_UNINSTALL)
        notify_catalog_changed();
    return success;
}

size_t pxa_host_list_app_permissions(const char *identity_key,
                                     pxa_host_app_permission_t *permissions,
                                     size_t capacity) {
    if (!g_host_ready || identity_key == NULL || identity_key[0] == '\0')
        return 0;
    return pxa_esp_host_list_app_permissions(identity_key, permissions,
                                             capacity);
}

bool pxa_host_set_app_permission(const char *identity_key,
                                 size_t permission_index, bool granted) {
    if (!g_host_ready || identity_key == NULL || identity_key[0] == '\0')
        return false;
    return pxa_esp_host_set_permission(identity_key, permission_index, granted);
}

bool pxa_host_ready(void) {
    return g_host_ready;
}

pxa_status_t pxa_host_inspect_ui(char *output, size_t capacity, size_t *size) {
    return g_host_ready ? pxa_esp_host_inspect_ui(output, capacity, size) : PXA_STATUS_BAD_STATE;
}

bool pxa_host_resource_memory_snapshot(
    pxa_host_resource_memory_snapshot_t *snapshot) {
    pxa_memory_stats_t stats;
    size_t fixed_bytes = 0;
    if (!g_host_ready || snapshot == NULL) return false;
    pxa_esp_resource_memory_stats(&stats, &fixed_bytes);
    memset(snapshot, 0, sizeof(*snapshot));
    for (unsigned cls = 0; cls < PXA_MEMORY_CLASSES; ++cls) {
        snapshot->current[cls] = stats.charged[cls];
        snapshot->peak[cls] = stats.peak[cls];
        snapshot->temporary_peak[cls] = stats.temporary_peak[cls];
        for (unsigned kind = 0; kind < PXA_MEMORY_KINDS; ++kind)
            snapshot->by_kind[kind][cls] = stats.by_kind[kind][cls];
    }
    snapshot->fixed_bytes = fixed_bytes;
    snapshot->denied = stats.denied;
    snapshot->allocation_failures = stats.allocation_failures;
    return true;
}

bool pxa_host_is_active(const char *identity_key) {
    return g_host_ready && pxa_esp_host_is_active(identity_key);
}

bool pxa_host_captures_volume_keys(void) {
    return g_host_ready && pxa_esp_host_captures_volume_keys();
}

bool pxa_host_post_key(pxa_host_key_t key) {
    if (!g_host_ready || key < PXA_HOST_KEY_VOLUME_UP ||
        key > PXA_HOST_KEY_VOLUME_DOWN_RELEASED) {
        return false;
    }
    return pxa_esp_host_post_key((uint16_t)key);
}

bool pxa_host_set_color_scheme(pxa_host_color_scheme_t color_scheme) {
    return g_host_ready && pxa_esp_host_set_color_scheme(color_scheme);
}

bool pxa_host_set_ui_palette(const uint32_t rgba[10]) {
    return g_host_ready && pxa_esp_host_set_ui_palette(rgba);
}

bool pxa_host_set_ui_palette_extended(const uint32_t rgba[32]) {
    return g_host_ready && pxa_esp_host_set_ui_palette_extended(rgba);
}

bool pxa_host_set_ui_metrics(uint16_t base_spacing_px, uint16_t base_radius_px) {
    return g_host_ready && pxa_esp_host_set_ui_metrics(base_spacing_px, base_radius_px);
}

bool pxa_host_set_locale(const char *locale, uint8_t text_direction) {
    return g_host_ready && pxa_esp_host_set_locale(locale, text_direction);
}

bool pxa_host_set_window_insets(const pxa_window_insets_t *safe_insets,
                                const pxa_window_insets_t *system_bar_insets) {
    bool ready;
    pxa_window_insets_t safe;
    pxa_window_insets_t bars;
    if (safe_insets == NULL && system_bar_insets == NULL) return false;
    portENTER_CRITICAL(&g_callback_lock);
    if (safe_insets != NULL) g_safe_insets = *safe_insets;
    if (system_bar_insets != NULL) g_system_bar_insets = *system_bar_insets;
    g_window_insets_valid = true;
    safe = g_safe_insets;
    bars = g_system_bar_insets;
    ready = g_host_ready;
    portEXIT_CRITICAL(&g_callback_lock);
    return !ready || pxa_esp_host_set_window_insets(&safe, &bars);
}

bool pxa_host_set_display_geometry(uint32_t shape, const uint16_t radii[4]) {
    return g_host_ready && pxa_esp_host_set_display_geometry(shape, radii);
}

void pxa_host_set_runtime_event_callback(pxa_host_runtime_event_fn callback,
                                         void *context) {
    pxa_esp_host_set_runtime_event_callback(callback, context);
}

void pxa_host_set_window_changed_callback(
    pxa_host_window_changed_fn callback, void *context) {
    pxa_esp_host_set_window_changed_callback(callback, context);
}

void pxa_host_set_system_request_callback(pxa_host_system_request_fn callback,
                                          void *context) {
    pxa_esp_host_set_system_request_callback(callback, context);
}

/* The running Package is known by its full key: two publishers may use the
 * same App ID. */
bool pxa_host_complete_system_request(const pxa_host_system_caller_t *caller,
                                      pxa_request_token_t request_token, int32_t status,
                                      const void *payload,
                                      size_t payload_size) {
    char identity[PXA_HOST_PACKAGE_ID_MAX];
    return caller != NULL &&
           format_identity_key(caller->publisher_root, caller->app_id, identity) &&
           pxa_esp_host_complete_system_request(
               identity, caller->runtime_component, request_token, status,
               payload, payload_size);
}

bool pxa_host_post_system_event(const pxa_host_system_caller_t *caller,
                                uint16_t opcode, pxa_request_token_t request_token,
                                const void *payload,
                                size_t payload_size) {
    char identity[PXA_HOST_PACKAGE_ID_MAX];
    return caller != NULL &&
           format_identity_key(caller->publisher_root, caller->app_id, identity) &&
           pxa_esp_host_post_system_event(identity, caller->runtime_component,
                                          opcode, request_token, payload,
                                          payload_size);
}

bool pxa_host_post_app_system_event(const char *identity_key, uint16_t opcode,
                                    const void *payload, size_t payload_size) {
    return pxa_esp_host_post_app_system_event(identity_key, opcode, payload,
                                              payload_size);
}

bool pxa_host_accepts_controller_input(void) {
    return g_host_ready && pxa_esp_host_accepts_controller_input();
}

static atomic_bool external_controller_connected;

bool pxa_host_external_controller_connected(void) {
    return atomic_load(&external_controller_connected);
}

bool pxa_host_post_controller_state(uint8_t controller, bool connected,
    uint32_t buttons) {
    if (!g_host_ready || (!connected && buttons != 0) ||
        (buttons & ~PXA_HOST_CONTROLLER_BUTTON_MASK) != 0)
        return false;
    if (controller == 0 && pxa_host_external_controller_connected()) return true;
    return pxa_esp_host_post_controller_state(controller, connected, buttons);
}

bool pxa_host_post_external_controller_state(bool connected, uint32_t buttons) {
    return pxa_host_post_external_gamepad(connected, buttons, 0, 0, NULL);
}

bool pxa_host_post_external_gamepad(bool connected, uint32_t buttons,
                                    uint32_t stick_buttons, uint8_t sticks,
                                    const int16_t axes[4]) {
    if ((!connected && (buttons || stick_buttons || sticks)) || sticks > 3 ||
        (sticks && axes == NULL) || ((buttons | stick_buttons) & ~PXA_HOST_CONTROLLER_BUTTON_MASK))
        return false;
    atomic_store(&external_controller_connected, connected);
    return g_host_ready &&
        pxa_esp_host_post_gamepad(0, connected, buttons, stick_buttons, sticks, axes);
}

void pxa_host_set_audio_sink(pxa_host_audio_submit_fn submit,
                             pxa_host_audio_flush_fn flush,
                             void *context) {
    pxa_esp_host_set_audio_sink(submit, flush, context);
}

void pxa_host_set_audio_sound_track_sink(pxa_host_audio_sound_track_fn play,
    pxa_host_audio_sound_control_fn control, void *context) {
    pxa_esp_host_set_audio_sound_track_sink(play, control, context);
}

void pxa_host_set_audio_sound_sink(pxa_host_audio_sound_fn play, void *context) {
    pxa_esp_host_set_audio_sound_sink(play,context);
}
void pxa_host_set_audio_music_sink(const pxa_host_audio_music_sink_t *sink) {
    pxa_esp_host_set_audio_music_sink(sink);
}
void pxa_host_audio_notify(void) { pxa_esp_host_audio_notify(); }
void pxa_host_io_notify(void) { pxa_esp_host_io_notify(); }

void pxa_host_set_audio_asset_sink(
    pxa_host_audio_asset_play_fn play,
    pxa_host_audio_asset_control_fn control, void *context) {
    pxa_esp_host_set_audio_asset_sink(play, control, context);
}

#endif

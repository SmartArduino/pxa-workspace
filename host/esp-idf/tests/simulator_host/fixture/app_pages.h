// SPDX-License-Identifier: MIT
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "lvgl.h"

/* Minimal product-side contract for the simulator host smoke test. */
#define APP_PAGES_APP_PERMISSION_MAX 32
#define APP_PAGES_APP_PERMISSION_NAME_MAX 96
#define APP_PAGES_PACKAGE_PREVIEW_PERMISSION_MAX 32
#define APP_PAGES_FILE_MANAGER_ROOT "smoke state/inbox"

typedef enum {
    APP_PAGES_APP_ACTION_INSTALL,
    APP_PAGES_APP_ACTION_UNINSTALL,
    APP_PAGES_APP_ACTION_CLEAR_DATA,
    APP_PAGES_APP_ACTION_ENABLE,
    APP_PAGES_APP_ACTION_DISABLE,
} app_pages_app_action_t;

typedef struct {
    const lv_image_dsc_t *image_dsc;
    void (*release_cb)(void *);
    void *release_user_data;
} app_pages_app_icon_t;

typedef struct {
    char id[64], name[64], version[64];
    app_pages_app_icon_t icon;
    bool runnable;
} app_pages_app_t;

typedef struct {
    char id[64], name[64], version[64], staged_version[64];
    app_pages_app_icon_t icon;
    bool enabled, built_in, installed, staged, active, has_private_data;
    uint8_t permission_count, granted_permission_count;
    bool has_release_sequence, has_staged_release_sequence;
    uint64_t release_sequence, staged_release_sequence;
    bool downgrade_warning, signer_rollback_warning;
} app_pages_managed_app_t;

typedef struct {
    char name[APP_PAGES_APP_PERMISSION_NAME_MAX], scope[1025];
    bool required, granted;
} app_pages_app_permission_t;

typedef struct {
    app_pages_app_t app;
    char description[512];
    app_pages_app_permission_t permissions[APP_PAGES_PACKAGE_PREVIEW_PERMISSION_MAX];
    size_t permission_count;
} app_pages_package_preview_t;

typedef struct {
    uint32_t prompt_id;
    char app_name[64], permission_name[APP_PAGES_APP_PERMISSION_NAME_MAX], scope[1025];
} app_pages_runtime_permission_prompt_t;

typedef size_t (*fixture_catalog_fn)(app_pages_app_t *, size_t, void *);
typedef bool (*fixture_launch_fn)(const char *, void *);
typedef size_t (*fixture_manager_fn)(app_pages_managed_app_t *, size_t, void *);
typedef bool (*fixture_action_fn)(app_pages_app_action_t, const char *, void *);
typedef bool (*fixture_preview_fn)(const char *, app_pages_package_preview_t *, void *);
typedef size_t (*fixture_permissions_fn)(const char *, app_pages_app_permission_t *, size_t, void *);
typedef bool (*fixture_permission_set_fn)(const char *, size_t, bool, void *);
typedef bool (*fixture_prompt_fn)(uint32_t, bool, void *);
typedef bool (*fixture_back_fn)(void *);

void app_pages_set_app_catalog_callbacks(fixture_catalog_fn, fixture_launch_fn, void *);
void app_pages_set_app_manager_callbacks(fixture_manager_fn, fixture_action_fn, void *);
void app_pages_set_package_install_callback(fixture_launch_fn, void *);
void app_pages_set_package_preview_callback(fixture_preview_fn, void *);
void app_pages_set_app_permission_callbacks(fixture_permissions_fn, fixture_permission_set_fn, void *);
void app_pages_set_runtime_permission_response_callback(fixture_prompt_fn, void *);
void app_pages_set_back_request_callback(fixture_back_fn, void *);
void app_pages_release_app_icon(app_pages_app_icon_t *);
void app_pages_dismiss_app_launch(void);
void app_pages_post_toast(const char *, uint32_t);
bool app_pages_post_runtime_permission_prompt(const app_pages_runtime_permission_prompt_t *);
void app_pages_dismiss_runtime_permission_prompt(uint32_t);
const lv_font_t *app_pages_get_text_font(void);
const lv_font_t *app_pages_get_title_font(void);

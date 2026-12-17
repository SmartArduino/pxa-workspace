// SPDX-License-Identifier: MIT
#include "app_pages.h"
#include <assert.h>
#include <string.h>

static fixture_catalog_fn catalog_callback;
static fixture_manager_fn manager_callback;
static fixture_back_fn back_callback;

void app_pages_set_app_catalog_callbacks(fixture_catalog_fn catalog, fixture_launch_fn launch,
                                       void *context)
{
    assert(launch && !context);
    catalog_callback = catalog;
}

void app_pages_set_app_manager_callbacks(fixture_manager_fn manager, fixture_action_fn action,
                                        void *context)
{
    assert(action && !context);
    manager_callback = manager;
}

void app_pages_set_package_install_callback(fixture_launch_fn install, void *context)
{
    assert(install && !context);
}

void app_pages_set_package_preview_callback(fixture_preview_fn preview, void *context)
{
    assert(preview && !context);
}

void app_pages_set_app_permission_callbacks(fixture_permissions_fn list, fixture_permission_set_fn set,
                                           void *context)
{
    assert(list && set && !context);
}

void app_pages_set_runtime_permission_response_callback(fixture_prompt_fn answer, void *context)
{
    assert(answer && !context);
}

void app_pages_set_back_request_callback(fixture_back_fn back, void *context)
{
    assert(back && !context);
    back_callback = back;
}

void app_pages_release_app_icon(app_pages_app_icon_t *icon)
{
    if (icon->release_cb) icon->release_cb(icon->release_user_data);
    memset(icon, 0, sizeof(*icon));
}

void app_pages_dismiss_app_launch(void) {}
void app_pages_post_toast(const char *message, uint32_t duration)
{
    (void)message;
    (void)duration;
}

bool app_pages_post_runtime_permission_prompt(const app_pages_runtime_permission_prompt_t *prompt)
{
    (void)prompt;
    return false;
}

void app_pages_dismiss_runtime_permission_prompt(uint32_t id) { (void)id; }
const lv_font_t *app_pages_get_text_font(void) { return LV_FONT_DEFAULT; }
const lv_font_t *app_pages_get_title_font(void) { return LV_FONT_DEFAULT; }

bool fixture_callbacks_ready(void)
{
    return catalog_callback && manager_callback && back_callback &&
           !catalog_callback(NULL, 0, NULL) && !manager_callback(NULL, 0, NULL) &&
           !back_callback(NULL);
}

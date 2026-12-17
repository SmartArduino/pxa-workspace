// SPDX-License-Identifier: Apache-2.0
#include "../components/pxa_embed/internal.h"
#include "pxa/pxa_embed_system.h"
#include "pxa/pxa_esp_surface.h"
#include "pxsys/lvgl_renderer.h"
#include <assert.h>
#include <string.h>

static pxsys_esp_pxa_bridge_config_t bridge;
static lv_obj_t *parent;
static bool interactive = true, unlocked = true, visible, ready;
static unsigned transitions, notifications, backs;
static char system_token, bridge_token, renderer_token;

bool pxa_host_initialize_with_ui_parent(void *p) {
    assert(p && (!parent || p == parent));
    parent = p;
    return true;
}
bool pxa_host_start_runtime(void) { return ready; }
bool pxa_host_runtime_back(void) { ++backs; return true; }
bool pxa_host_set_display_interactive(bool enabled) {
    assert(enabled != interactive);
    ++transitions;
    interactive = enabled;
    return true;
}
void pxa_esp_surface_set_display_unlocked(bool enabled) { unlocked = enabled; }
void pxa_apps_bind(pxsys_standard_system_t *s) { (void)s; }
void pxa_apps_task_changed(pxsys_instance_ref_t ref, bool fg) { (void)ref; (void)fg; }
void pxa_apps_catalog_changed(void) {}
void pxsys_display_profile_init(pxsys_display_profile_t *p, uint32_t w, uint32_t h) {
    assert(w == 320 && h == 240);
    memset(p, 0, sizeof(*p));
}
void pxsys_lvgl_renderer_config_init(pxsys_lvgl_renderer_config_t *cfg) {
    memset(cfg, 0, sizeof(*cfg));
}
pxsys_status_t pxsys_lvgl_renderer_create(const pxsys_lvgl_renderer_config_t *cfg,
                                          pxsys_lvgl_renderer_t **out) {
    assert(cfg->parent == parent);
    *out = (void *)&renderer_token;
    return PXSYS_STATUS_OK;
}
pxsys_status_t pxsys_lvgl_renderer_provider(pxsys_lvgl_renderer_t *r,
                                            pxsys_renderer_provider_t *out) {
    (void)r;
    memset(out, 0, sizeof(*out));
    return PXSYS_STATUS_OK;
}
pxsys_status_t pxsys_lvgl_renderer_destroy(pxsys_lvgl_renderer_t *r) {
    assert(r == (void *)&renderer_token);
    return PXSYS_STATUS_OK;
}
void pxsys_standard_system_config_init(pxsys_standard_system_config_t *cfg) {
    memset(cfg, 0, sizeof(*cfg));
}
pxsys_status_t pxsys_standard_system_create(const pxsys_standard_system_config_t *cfg,
                                            pxsys_standard_system_t **out) {
    assert(cfg->initial_renderer);
    *out = (void *)&system_token;
    return PXSYS_STATUS_OK;
}
pxsys_status_t pxsys_standard_system_destroy(pxsys_standard_system_t *s) {
    assert(s == (void *)&system_token);
    return PXSYS_STATUS_OK;
}
void pxsys_esp_pxa_bridge_config_init(pxsys_esp_pxa_bridge_config_t *cfg) {
    memset(cfg, 0, sizeof(*cfg));
    cfg->struct_size = sizeof(*cfg);
}
pxsys_status_t pxsys_esp_pxa_bridge_create(const pxsys_esp_pxa_bridge_config_t *cfg,
                                           pxsys_esp_pxa_bridge_t **out) {
    bridge = *cfg;
    *out = (void *)&bridge_token;
    return PXSYS_STATUS_OK;
}
pxsys_status_t pxsys_esp_pxa_bridge_destroy(pxsys_esp_pxa_bridge_t *b) {
    assert(b == (void *)&bridge_token);
    return PXSYS_STATUS_OK;
}
static bool cover_on_show;
static void notify(void *ctx, bool value) {
    assert(ctx == &notifications && value != visible);
    visible = value;
    ++notifications;
    if (value && cover_on_show)
        assert(pxa_embed_set_suspended(PXA_EMBED_COVERED, true) == PXA_STATUS_OK);
}
int main(void) {
    lv_init();
    lv_display_t *display = lv_display_create(320, 240);
    const pxa_port_t port = {.struct_size = sizeof(port), .width = 320, .height = 240};
    pxa_embed_config_t config = PXA_EMBED_CONFIG_INIT();
    config.port = &port;
    config.context = &notifications;
    config.app_visible = notify;
    assert(pxa_embed_set_suspended(PXA_EMBED_COVERED, true) == PXA_STATUS_BAD_STATE);
    assert(pxa_embed_start(&config) == PXA_STATUS_UNAVAILABLE);
    ready = true;
    assert(pxa_embed_start(&config) == PXA_STATUS_OK);
    assert(pxa_embed_start(&config) == PXA_STATUS_BUSY);
    assert(lv_obj_get_parent(parent) == lv_layer_top());
    assert(!lv_obj_is_clickable(parent));
    lv_obj_t *child = lv_label_create(parent);
    pxsys_instance_ref_t ref = {.slot = 1, .generation = 1};
    bridge.task_foregrounded(NULL, ref);
    assert(visible && pxa_embed_back() && backs == 1);
    assert(pxa_embed_set_suspended(0, true) == PXA_STATUS_INVALID_ARGUMENT);
    assert(pxa_embed_set_suspended(PXA_EMBED_COVERED, true) == PXA_STATUS_OK);
    assert(!interactive && !unlocked && !visible && !pxa_embed_back());
    assert(lv_obj_is_hidden(parent));
    lv_obj_t *old = lv_screen_active();
    lv_screen_load(lv_obj_create(NULL));
    lv_obj_delete(old);
    assert(lv_obj_is_valid(child));
    assert(pxa_embed_set_suspended(PXA_EMBED_PAGE_HIDDEN, true) == PXA_STATUS_OK);
    assert(pxa_embed_set_suspended(PXA_EMBED_SLEEPING, true) == PXA_STATUS_OK);
    assert(pxa_embed_set_suspended(PXA_EMBED_COVERED, false) == PXA_STATUS_OK);
    assert(pxa_embed_set_suspended(PXA_EMBED_SLEEPING, false) == PXA_STATUS_OK);
    assert(!visible && !unlocked && transitions == 1 && notifications == 2);
    assert(pxa_embed_set_suspended(PXA_EMBED_PAGE_HIDDEN, false) == PXA_STATUS_OK);
    assert(visible && unlocked && interactive && transitions == 2 && notifications == 3);
    assert(!lv_obj_is_hidden(parent));
    assert(pxa_embed_set_suspended(PXA_EMBED_SLEEPING, true) == PXA_STATUS_OK);
    bridge.task_destroyed(ref);
    assert(pxa_embed_set_suspended(PXA_EMBED_SLEEPING, false) == PXA_STATUS_OK);
    assert(!visible && notifications == 4 && !pxa_embed_back());
    cover_on_show = true;
    bridge.task_foregrounded(NULL, ref);
    assert(!visible && notifications == 6 && !pxa_embed_back());
    bridge.task_destroyed(ref);
    assert(pxa_embed_set_suspended(PXA_EMBED_COVERED, false) == PXA_STATUS_OK);
    assert(!visible && notifications == 6);
    lv_display_delete(display);
    lv_deinit();
    return 0;
}

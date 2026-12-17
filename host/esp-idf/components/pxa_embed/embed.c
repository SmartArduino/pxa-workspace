// SPDX-License-Identifier: Apache-2.0
#include "internal.h"
#include "pxa/pxa_embed_system.h"
#include "pxa/pxa_esp_surface.h"
#include "pxsys/lvgl_renderer.h"
#include <stdlib.h>

static pxa_embed_config_t product;
static pxsys_esp_pxa_bridge_config_t observers;
static pxsys_esp_pxa_bridge_t *active_bridge;
static pxsys_instance_ref_t visible;
static bool showing;
static unsigned suspended;
static lv_obj_t *guest_parent;

static void catalog_changed(void *context) {
    if (observers.catalog_synced) observers.catalog_synced(context);
    pxa_apps_catalog_changed();
}

static void foregrounded(const pxsys_app_identity_t *app, pxsys_instance_ref_t instance) {
    if (observers.task_foregrounded) observers.task_foregrounded(app, instance);
    visible = instance;
    bool notify = !showing && !suspended;
    showing = true;
    /* Navigation callbacks may synchronously cover the Guest or route Back. */
    if (notify && product.app_visible) product.app_visible(product.context, true);
    pxa_apps_task_changed(instance, true);
}

static void destroyed(pxsys_instance_ref_t instance) {
    if (observers.task_destroyed) observers.task_destroyed(instance);
    if (showing && visible.slot == instance.slot && visible.generation == instance.generation) {
        showing = false;
        if (!suspended && product.app_visible) product.app_visible(product.context, false);
    }
    pxa_apps_task_changed(instance, false);
}

pxsys_status_t pxa_embed_attach_system(const pxsys_esp_pxa_bridge_config_t *config,
                                        pxsys_esp_pxa_bridge_t **output) {
    if (!config || config->struct_size != sizeof(*config) || !output)
        return PXSYS_STATUS_INVALID_ARGUMENT;
    if (active_bridge) return PXSYS_STATUS_BUSY;
    pxsys_esp_pxa_bridge_config_t wrapped = *config;
    wrapped.catalog_synced = catalog_changed;
    wrapped.task_foregrounded = foregrounded;
    wrapped.task_destroyed = destroyed;
    pxsys_status_t status = pxsys_esp_pxa_bridge_create(&wrapped, output);
    if (status == PXSYS_STATUS_OK) {
        observers = *config;
        active_bridge = *output;
        pxa_apps_bind(config->system);
    }
    return status;
}

pxsys_status_t pxa_embed_detach_system(pxsys_esp_pxa_bridge_t *bridge) {
    if (!bridge || bridge != active_bridge) return PXSYS_STATUS_INVALID_ARGUMENT;
    pxsys_status_t status = pxsys_esp_pxa_bridge_destroy(bridge);
    if (status == PXSYS_STATUS_OK) {
        active_bridge = NULL;
        pxa_apps_bind(NULL);
        observers = (pxsys_esp_pxa_bridge_config_t){0};
        product = (pxa_embed_config_t){0};
        showing = false;
        suspended = 0;
    }
    return status;
}

static void *allocate(void *context, size_t bytes) { (void)context; return malloc(bytes); }
static void release(void *context, void *memory) { (void)context; free(memory); }

pxa_status_t pxa_embed_start(const pxa_embed_config_t *config) {
    if (!config || config->struct_size != sizeof(*config) || !config->port)
        return PXA_STATUS_INVALID_ARGUMENT;
    if (active_bridge) return PXA_STATUS_BUSY;
    lv_lock();
    lv_display_t *display = lv_display_get_default();
    int32_t width = display ? lv_display_get_horizontal_resolution(display) : 0;
    int32_t height = display ? lv_display_get_vertical_resolution(display) : 0;
    uint32_t dpi = display ? lv_display_get_dpi(display) : 0;
    lv_unlock();
    if (width <= 0 || height <= 0) return PXA_STATUS_BAD_STATE;
    if (!pxa_port_register(config->port)) return PXA_STATUS_INVALID_ARGUMENT;
    /* Both the retained Guest adapter and the System renderer must survive a
     * product screen change. The root is transparent and never intercepts
     * input itself. A retry reuses the same Host-owned parent. */
    if (!guest_parent) {
        lv_lock();
        guest_parent = lv_obj_create(lv_layer_top());
        if (guest_parent) {
            lv_obj_remove_style_all(guest_parent);
            lv_obj_set_size(guest_parent, LV_PCT(100), LV_PCT(100));
            lv_obj_set_clickable(guest_parent, false);
            lv_obj_set_scrollable(guest_parent, false);
        }
        lv_unlock();
        if (!guest_parent) return PXA_STATUS_RESOURCE_LIMIT;
    }
    if (!pxa_host_initialize_with_ui_parent(guest_parent)) return PXA_STATUS_UNAVAILABLE;

    pxsys_standard_system_t *system = config->system;
    pxsys_lvgl_renderer_t *renderer = NULL;
    pxsys_allocator_t allocator = {.struct_size = sizeof(allocator), .allocate = allocate, .release = release};
    pxsys_esp_pxa_bridge_config_t bridge_config;
    pxsys_esp_pxa_bridge_config_init(&bridge_config);
    pxsys_esp_pxa_bridge_t *bridge = NULL;
    pxsys_status_t status = PXSYS_STATUS_OK;
    lv_lock();
    if (!system) {
        pxsys_lvgl_renderer_config_t render;
        pxsys_lvgl_renderer_config_init(&render);
        render.allocator = allocator;
        render.parent = guest_parent;
        pxsys_renderer_provider_t provider;
        status = pxsys_lvgl_renderer_create(&render, &renderer);
        if (status != PXSYS_STATUS_OK) goto failed;
        status = pxsys_lvgl_renderer_provider(renderer, &provider);
        if (status != PXSYS_STATUS_OK) goto failed;
        pxsys_standard_system_config_t cfg;
        pxsys_standard_system_config_init(&cfg);
        cfg.allocator = allocator;
        cfg.max_apps = bridge_config.max_packages;
        cfg.initial_renderer = &provider;
        pxsys_display_profile_init(&cfg.initial_display, width, height);
        cfg.initial_display.density_dpi = dpi ? dpi : 160;
        status = pxsys_standard_system_create(&cfg, &system);
        if (status != PXSYS_STATUS_OK) goto failed;
    }
    bridge_config.system = system;
    bridge_config.allocator = allocator;
    status = pxa_embed_attach_system(&bridge_config, &bridge);
    if (status != PXSYS_STATUS_OK) goto failed;
    product = *config;
    lv_unlock();
    if (pxa_host_start_runtime()) return PXA_STATUS_OK;
    lv_lock();
    status = PXSYS_STATUS_UNAVAILABLE;
    if (pxa_embed_detach_system(bridge) != PXSYS_STATUS_OK) {
        lv_unlock();
        return PXA_STATUS_BAD_STATE;
    }
failed:
    if (!config->system && system) (void)pxsys_standard_system_destroy(system);
    if (renderer) (void)pxsys_lvgl_renderer_destroy(renderer);
    lv_unlock();
    return status == PXSYS_STATUS_NO_MEMORY ? PXA_STATUS_RESOURCE_LIMIT : PXA_STATUS_UNAVAILABLE;
}

bool pxa_embed_can_select_file(void) { return product.select_file != NULL; }
void pxa_embed_select_file(void) {
    if (product.select_file) product.select_file(product.context);
}

pxa_status_t pxa_embed_set_suspended(pxa_embed_suspend_reason_t reason, bool pause) {
    if (reason != PXA_EMBED_COVERED && reason != PXA_EMBED_PAGE_HIDDEN &&
        reason != PXA_EMBED_SLEEPING) return PXA_STATUS_INVALID_ARGUMENT;
    if (!active_bridge || !guest_parent || !product.struct_size) return PXA_STATUS_BAD_STATE;
    unsigned next = pause ? suspended | (unsigned)reason : suspended & ~(unsigned)reason;
    bool changed = !!next != !!suspended;
    if (changed && !pxa_host_set_display_interactive(!next)) return PXA_STATUS_UNAVAILABLE;
    suspended = next;
    if (changed) {
        lv_obj_set_hidden(guest_parent, next != 0);
        pxa_esp_surface_set_display_unlocked(!next);
        if (showing && product.app_visible) product.app_visible(product.context, !next);
    }
    return PXA_STATUS_OK;
}

#ifndef PXA_EMBED_MANAGER
pxa_status_t pxa_embed_manager_mount(lv_obj_t *parent) {
    (void)parent;
    return PXA_STATUS_UNSUPPORTED;
}
#endif

bool pxa_embed_back(void) {
    if (suspended) return false;
    if (showing) return pxa_host_runtime_back();
#ifdef PXA_EMBED_MANAGER
    return pxa_embed_manager_back();
#else
    return false;
#endif
}

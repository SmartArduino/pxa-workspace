#include "pxa_esp_ui_shell.h"

#if defined(ESP_PLATFORM)

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_log.h"
#include "lvgl.h"
#include "pxa_esp_ui_dispatch.h"
#include "pxa/lvgl/pxa_lvgl_default_app_icon.h"

#include "pxa_esp_host.h"
#include "../runtime/pxa_esp_ime.h"
#include "pxa_esp_dialog_layout.h"
#include "pxa_esp_dialog_style.h"
#include "pxa_esp_system_overlay.h"
#include "pxa_esp_package_icon.h"
#include "pxa_esp_package_store.h"
#include "pxa/ui.h"
#include "pxa/pxa_esp_surface.h"

#define PXA_UI_SHELL_TAG "PxaUiShell"

typedef struct {
    pxa_esp_ui_permission_prompt_t prompt;
} permission_prompt_copy_t;

typedef struct {
    pxa_esp_ui_unresponsive_prompt_t prompt;
} unresponsive_prompt_copy_t;

typedef struct {
    uint32_t duration_ms;
    char message[192];
} toast_copy_t;

static lv_obj_t *g_permission_dialog;
static lv_obj_t *g_unresponsive_dialog;
static lv_obj_t *g_toast;
static lv_obj_t *g_launch_overlay;
static pxa_host_icon_t g_launch_icon;
static char g_launch_identity[PXA_ESP_PACKAGE_ID_BYTES];
static char g_requested_launch_identity[PXA_ESP_PACKAGE_ID_BYTES];
static bool g_launch_update_pending;
static lv_timer_t *g_launch_timeout;
static lv_timer_t *g_toast_timer;
static uint32_t g_permission_prompt_id;
static uint32_t g_unresponsive_prompt_id;
static uint32_t g_pending_unresponsive_prompt_id;

extern const lv_font_t font_puhui_basic_14_1 __attribute__((weak));
extern const lv_font_t font_puhui_basic_20_4 __attribute__((weak));

static const lv_font_t *system_body_font(void) {
    const lv_font_t *font = pxa_esp_host_ui_body_font();
    return font != NULL ? font : pxa_esp_ui_shell_text_font();
}

static const lv_font_t *system_title_font(void) {
    const lv_font_t *font = pxa_esp_host_ui_title_font();
    return font != NULL ? font : pxa_esp_ui_shell_title_font();
}

static lv_color_t system_color(uint8_t index) {
    return lv_color_hex(pxa_esp_host_ui_color(index) >> 8);
}

static lv_result_t schedule_on_lvgl(lv_async_cb_t callback, void *context) {
    lv_result_t result;
    lv_lock();
    result = pxa_esp_ui_post(callback, context);
    lv_unlock();
    return result;
}

static void close_dialog(lv_obj_t **dialog) {
    if (*dialog == NULL) return;
    pxa_esp_system_overlay_remove(*dialog);
    lv_obj_add_flag(*dialog, LV_OBJ_FLAG_HIDDEN);
    lv_obj_delete_async(*dialog);
    *dialog = NULL;
}

static void refresh_scrolled_overlay(lv_event_t *event) {
    (void)event;
    pxa_esp_system_overlay_refresh();
}

static void board_launch_timeout(void);
static void close_launch(void) {
    if (pxa_board_set_ui_alarm) (void)pxa_board_set_ui_alarm(board_launch_timeout, 0);
    if (g_launch_timeout != NULL) {
        lv_timer_delete(g_launch_timeout);
        g_launch_timeout = NULL;
    }
    if (g_launch_overlay != NULL) {
        lv_obj_delete(g_launch_overlay);
        g_launch_overlay = NULL;
        pxa_esp_system_overlay_set_fullscreen_opaque(false);
    }
    if (g_launch_icon.release != NULL)
        g_launch_icon.release(g_launch_icon.release_context);
    memset(&g_launch_icon, 0, sizeof(g_launch_icon));
    g_launch_identity[0] = '\0';
}

static void launch_timeout(lv_timer_t *timer) {
    (void)timer;
    g_launch_timeout = NULL;
    if (strcmp(g_requested_launch_identity, g_launch_identity) == 0)
        g_requested_launch_identity[0] = '\0';
    close_launch();
}
static void board_launch_timeout(void) { launch_timeout(NULL); }

#if CONFIG_PXSYS_REFERENCE_UI_ANIMATIONS
static void launch_icon_scale(void *object, int32_t scale) {
    lv_obj_set_style_transform_scale_x(object, scale, 0);
    lv_obj_set_style_transform_scale_y(object, scale, 0);
}
#endif

static void update_launch(void *context) {
    (void)context;
    g_launch_update_pending = false;
    pxa_esp_package_icon_source_t source;
    if (strcmp(g_launch_identity, g_requested_launch_identity) == 0) return;
    close_launch();
    if (g_requested_launch_identity[0] == '\0') return;
    snprintf(g_launch_identity, sizeof(g_launch_identity), "%s",
             g_requested_launch_identity);
    memset(&source, 0, sizeof(source));
    if (pxa_esp_package_store_icon_source(g_launch_identity,
            PXA_ESP_PACKAGE_ICON_INSTALLED, &source))
        g_launch_icon = pxa_esp_package_icon_load(source.root,
                                                  source.relative_path);

    g_launch_overlay = lv_obj_create(lv_layer_top());
    lv_obj_remove_style_all(g_launch_overlay);
    lv_obj_set_size(g_launch_overlay, LV_PCT(100), LV_PCT(100));
    lv_obj_set_style_bg_color(g_launch_overlay,
                              system_color(PXA_UI_THEME_BACKGROUND), 0);
    lv_obj_set_style_bg_opa(g_launch_overlay, LV_OPA_COVER, 0);
    lv_obj_set_clickable(g_launch_overlay, true);
    lv_obj_set_scrollable(g_launch_overlay, false);
    lv_obj_move_to_index(g_launch_overlay, 0);

    lv_display_t *display = lv_obj_get_display(g_launch_overlay);
    const int32_t short_side = LV_MIN(lv_display_get_horizontal_resolution(display),
                                      lv_display_get_vertical_resolution(display));
    const int32_t icon_size = LV_MIN(short_side, LV_CLAMP(48, short_side / 6, 80));
    lv_obj_t *icon;
    if (g_launch_icon.image_dsc != NULL) {
        icon = lv_image_create(g_launch_overlay);
        lv_obj_set_size(icon, icon_size, icon_size);
        lv_image_set_src(icon, g_launch_icon.image_dsc);
        lv_image_set_inner_align(icon, LV_IMAGE_ALIGN_CONTAIN);
    } else {
        icon = pxa_lvgl_default_app_icon_create(g_launch_overlay, icon_size,
            system_color(PXA_UI_THEME_PRIMARY_CONTAINER),
            system_color(PXA_UI_THEME_PRIMARY));
    }
    lv_obj_center(icon);
#if CONFIG_PXSYS_REFERENCE_UI_ANIMATIONS
    lv_obj_set_style_transform_pivot_x(icon, LV_PCT(50), 0);
    lv_obj_set_style_transform_pivot_y(icon, LV_PCT(50), 0);
    lv_anim_t animation;
    lv_anim_init(&animation);
    lv_anim_set_var(&animation, icon);
    lv_anim_set_values(&animation, 176, LV_SCALE_NONE);
    lv_anim_set_exec_cb(&animation, launch_icon_scale);
    lv_anim_set_duration(&animation, 140);
    lv_anim_set_path_cb(&animation, lv_anim_path_ease_out);
    lv_anim_start(&animation);
#endif
    if (!pxa_board_set_ui_alarm || !pxa_board_set_ui_alarm(board_launch_timeout, 30000))
        g_launch_timeout = lv_timer_create(launch_timeout, 30000, NULL);
    if (g_launch_timeout != NULL)
        lv_timer_set_repeat_count(g_launch_timeout, 1);
    pxa_esp_system_overlay_set_fullscreen_opaque(true);
}

static void schedule_launch_update(void) {
    if (g_launch_update_pending) return;
    g_launch_update_pending = pxa_esp_ui_post(update_launch, NULL) == LV_RESULT_OK;
    if (!g_launch_update_pending) pxa_host_interrupt_launch_animation();
}

static lv_obj_t *create_dialog(const char *title, const char *body,
                               const char *left_text, lv_event_cb_t left_cb,
                               const char *right_text, lv_event_cb_t right_cb,
                               pxa_lvgl_action_t right_action) {
    pxa_esp_dialog_layout_t layout = pxa_esp_dialog_measure(
        lv_display_get_horizontal_resolution(lv_display_get_default()),
        lv_display_get_vertical_resolution(lv_display_get_default()),
        title, body, NULL, system_title_font(), system_body_font(), 3, 0,
        lv_display_get_dpi(lv_display_get_default()));
    lv_obj_t *mask = lv_obj_create(lv_layer_top());
    pxa_esp_dialog_style_mask(mask);

    lv_obj_t *panel = lv_obj_create(mask);
    pxa_esp_dialog_style_panel(panel);
    lv_obj_set_size(panel, layout.width, layout.height);
    lv_obj_center(panel);
    lv_obj_set_style_pad_all(panel, layout.padding, 0);

    lv_obj_t *title_label = lv_label_create(panel);
    lv_label_set_text(title_label, title);
    lv_obj_set_width(title_label, LV_PCT(100));
    lv_obj_set_style_text_color(title_label, system_color(PXA_UI_THEME_TEXT), 0);
    lv_obj_set_style_text_font(title_label, system_title_font(), 0);

    lv_obj_t *content = lv_obj_create(panel);
    lv_obj_remove_style_all(content);
    lv_obj_set_size(content, LV_PCT(100), layout.content_height);
    lv_obj_align(content, LV_ALIGN_TOP_LEFT, 0, layout.content_top);
    lv_obj_add_flag(content, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_scroll_dir(content, LV_DIR_VER);
    lv_obj_set_scrollbar_mode(content, LV_SCROLLBAR_MODE_AUTO);
    pxa_esp_dialog_style_scrollbar(content);

    lv_obj_t *body_label = lv_label_create(content);
    lv_label_set_text(body_label, body);
    lv_label_set_long_mode(body_label, LV_LABEL_LONG_WRAP);
    lv_obj_set_width(body_label, LV_PCT(100));
    lv_obj_set_height(body_label, LV_SIZE_CONTENT);
    lv_obj_set_style_text_color(body_label, system_color(PXA_UI_THEME_MUTED), 0);
    lv_obj_set_style_text_font(body_label, system_body_font(), 0);
    lv_obj_set_style_text_line_space(body_label, pxa_esp_dialog_scale(
        lv_display_get_dpi(lv_display_get_default()), 3), 0);
    lv_obj_add_event_cb(content, refresh_scrolled_overlay, LV_EVENT_SCROLL,
                        NULL);

    lv_obj_t *left = lv_button_create(panel);
    pxa_esp_dialog_style_button(left,false);
    lv_obj_set_size(left, layout.button_width, layout.button_height);
    lv_obj_set_style_pad_all(left, 0, 0);
    lv_obj_align(left, LV_ALIGN_BOTTOM_LEFT, 0, 0);
    lv_obj_add_event_cb(left, left_cb, LV_EVENT_CLICKED,
                        (void *)(uintptr_t)0);
    lv_obj_t *left_label = lv_label_create(left);
    lv_label_set_text(left_label, left_text);
    pxa_lvgl_dialog_center_action_label(left_label);

    lv_obj_t *right = lv_button_create(panel);
    pxa_esp_dialog_style_action(right,right_action);
    lv_obj_set_size(right, layout.button_width, layout.button_height);
    lv_obj_set_style_pad_all(right, 0, 0);
    lv_obj_align(right, LV_ALIGN_BOTTOM_RIGHT, 0, 0);
    lv_obj_add_event_cb(right, right_cb, LV_EVENT_CLICKED,
                        (void *)(uintptr_t)1);
    lv_obj_t *right_label = lv_label_create(right);
    lv_label_set_text(right_label, right_text);
    pxa_lvgl_dialog_center_action_label(right_label);
    pxa_esp_system_overlay_add(mask);
    return mask;
}

static void permission_response(lv_event_t *event) {
    const bool granted = (uintptr_t)lv_event_get_user_data(event) != 0;
    /* Keep the dialog when the answer could not be queued, so it can be given
     * again. The guest request would otherwise wait until the app stops. */
    if (!pxa_esp_host_respond_permission(g_permission_prompt_id, granted)) return;
    close_dialog(&g_permission_dialog);
    g_permission_prompt_id = 0;
}

static void show_permission(void *context) {
    permission_prompt_copy_t *copy = (permission_prompt_copy_t *)context;
    char body[300];
    const bool chinese = pxa_esp_host_locale_is_chinese();
    close_dialog(&g_permission_dialog);
    snprintf(body, sizeof(body), "%s\n%s\n%s", copy->prompt.app_name,
             copy->prompt.permission_name, copy->prompt.scope);
    g_permission_prompt_id = copy->prompt.prompt_id;
    g_permission_dialog = create_dialog(copy->prompt.is_uninstall ?
                                            (chinese ? "卸载确认" : "Uninstall confirmation") :
                                        copy->prompt.is_install ?
                                            (chinese ? "安装确认" : "Install confirmation") :
                                            (chinese ? "权限请求" : "Permission request"),
                                        body, copy->prompt.is_install ||
                                              copy->prompt.is_uninstall ?
                                            (chinese ? "取消" : "Cancel") :
                                            (chinese ? "拒绝" : "Deny"),
                                        permission_response, copy->prompt.is_uninstall ?
                                            (chinese ? "卸载" : "Uninstall") :
                                        copy->prompt.is_install ?
                                            (chinese ? "安装" : "Install") :
                                            (chinese ? "允许" : "Allow"),
                                        permission_response, copy->prompt.is_uninstall ?
                                            PXA_LVGL_ACTION_DANGER : PXA_LVGL_ACTION_PRIMARY);
    free(copy);
}

static void dismiss_permission(void *context) {
    const uint32_t prompt_id = (uint32_t)(uintptr_t)context;
    if (prompt_id == g_permission_prompt_id) {
        close_dialog(&g_permission_dialog);
        g_permission_prompt_id = 0;
    }
}

static void unresponsive_response(lv_event_t *event) {
    const bool wait = (uintptr_t)lv_event_get_user_data(event) != 0;
    const uint32_t prompt_id = g_unresponsive_prompt_id;
    close_dialog(&g_unresponsive_dialog);
    g_unresponsive_prompt_id = 0;
    (void)pxa_esp_host_respond_unresponsive(prompt_id, wait);
}

static void show_unresponsive(void *context) {
    unresponsive_prompt_copy_t *copy =
        (unresponsive_prompt_copy_t *)context;
    if (copy->prompt.prompt_id != g_pending_unresponsive_prompt_id) {
        free(copy);
        return;
    }
    g_pending_unresponsive_prompt_id = 0;
    char body[160];
    close_dialog(&g_unresponsive_dialog);
    const bool chinese = pxa_esp_host_locale_is_chinese();
    snprintf(body, sizeof(body), chinese ? "%s 无响应。" : "%s is not responding.",
             copy->prompt.app_name);
    g_unresponsive_prompt_id = copy->prompt.prompt_id;
    g_unresponsive_dialog = create_dialog(chinese ? "应用无响应" : "App not responding",
                                          body, chinese ? "停止" : "Stop",
                                          unresponsive_response, chinese ? "等待" : "Wait",
                                          unresponsive_response, PXA_LVGL_ACTION_PRIMARY);
    free(copy);
}

static void dismiss_unresponsive(void *context) {
    const uint32_t prompt_id = (uint32_t)(uintptr_t)context;
    if (prompt_id == g_unresponsive_prompt_id) {
        close_dialog(&g_unresponsive_dialog);
        g_unresponsive_prompt_id = 0;
    }
}

static void toast_timeout(lv_timer_t *timer) {
    if (timer) lv_timer_pause(timer);
    if (g_toast == NULL) return;
    lv_obj_set_hidden(g_toast, true);
    pxa_esp_system_overlay_remove(g_toast);
}

static void board_toast_timeout(void) { toast_timeout(NULL); }
static void show_toast(void *context) {
    toast_copy_t *copy = (toast_copy_t *)context;
    const bool board_timer = pxa_board_set_ui_alarm &&
        pxa_board_set_ui_alarm(board_toast_timeout, copy->duration_ms);
    if (!board_timer && g_toast_timer == NULL)
        g_toast_timer = lv_timer_create(toast_timeout, copy->duration_ms, NULL);
    if (!board_timer && g_toast_timer == NULL) {
        free(copy);
        return;
    }
    if (g_toast == NULL) {
        g_toast = lv_label_create(lv_layer_top());
        lv_obj_set_size(g_toast, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
        lv_obj_set_hidden(g_toast, true);
    }
    const pxa_lvgl_dialog_style_t style = pxa_esp_dialog_theme();
    pxa_lvgl_toast_style(g_toast, &style);
    const int32_t width = lv_display_get_horizontal_resolution(lv_display_get_default());
    lv_obj_set_style_max_width(g_toast, LV_MAX(1, LV_MIN(pxa_esp_dialog_px(388),
                               width - pxa_esp_dialog_px(24))), 0);
    if (strcmp(lv_label_get_text(g_toast), copy->message) != 0)
        lv_label_set_text(g_toast, copy->message);
    int32_t bottom = pxa_esp_dialog_px(36);
    int32_t top = 0;
    lv_obj_t *keyboard = pxa_esp_ime_navigation_root();
    if (keyboard != NULL) {
        lv_area_t area;
        lv_obj_get_coords(keyboard, &area);
        const int32_t height = lv_display_get_vertical_resolution(lv_display_get_default());
        if (width >= pxa_esp_dialog_px(450) && area.y1 < height * 3 / 5)
            top = pxa_esp_dialog_px(32);
        else
            bottom = LV_MAX(bottom, height - area.y1 + pxa_esp_dialog_px(12));
    }
    lv_obj_align(g_toast, top ? LV_ALIGN_TOP_MID : LV_ALIGN_BOTTOM_MID, 0, top ? top : -bottom);
    if (lv_obj_is_hidden(g_toast)) {
        lv_obj_set_hidden(g_toast, false);
        lv_obj_move_foreground(g_toast);
        pxa_esp_system_overlay_add(g_toast);
    } else {
        pxa_esp_system_overlay_refresh();
    }
    if (!board_timer) {
        lv_timer_set_period(g_toast_timer, copy->duration_ms);
        lv_timer_reset(g_toast_timer);
        lv_timer_resume(g_toast_timer);
    }
    free(copy);
}

void pxa_esp_ui_shell_bind(void) {
    pxa_esp_system_overlay_bind();
}

int pxa_esp_ui_shell_post_permission_prompt(
    const pxa_esp_ui_permission_prompt_t *prompt) {
    permission_prompt_copy_t *copy;
    if (prompt == NULL) return 0;
    copy = (permission_prompt_copy_t *)malloc(sizeof(*copy));
    if (copy == NULL) return 0;
    copy->prompt = *prompt;
    if (schedule_on_lvgl(show_permission, copy) == LV_RESULT_OK) return 1;
    free(copy);
    return 0;
}

void pxa_esp_ui_shell_dismiss_permission_prompt(uint32_t prompt_id) {
    (void)schedule_on_lvgl(dismiss_permission,
                           (void *)(uintptr_t)prompt_id);
}

int pxa_esp_ui_shell_post_unresponsive_prompt(
    const pxa_esp_ui_unresponsive_prompt_t *prompt) {
    unresponsive_prompt_copy_t *copy;
    if (prompt == NULL || prompt->prompt_id == 0) return 0;
    copy = (unresponsive_prompt_copy_t *)malloc(sizeof(*copy));
    if (copy == NULL) return 0;
    copy->prompt = *prompt;
    lv_lock();
    const lv_result_t result = pxa_esp_ui_post(show_unresponsive, copy);
    if (result == LV_RESULT_OK)
        g_pending_unresponsive_prompt_id = prompt->prompt_id;
    lv_unlock();
    if (result == LV_RESULT_OK) return 1;
    free(copy);
    return 0;
}

void pxa_esp_ui_shell_dismiss_unresponsive_prompt(uint32_t prompt_id) {
    lv_lock();
    /* Recovery can be queued before LVGL has opened the dialog. Invalidate
     * the pending show now because LVGL may dispatch newer timers first. */
    if (prompt_id == g_pending_unresponsive_prompt_id)
        g_pending_unresponsive_prompt_id = 0;
    if (prompt_id == g_unresponsive_prompt_id)
        (void)pxa_esp_ui_post(dismiss_unresponsive, (void *)(uintptr_t)prompt_id);
    lv_unlock();
}

void pxa_esp_ui_shell_post_toast(const char *message, uint32_t duration_ms) {
    toast_copy_t *copy;
    ESP_LOGW(PXA_UI_SHELL_TAG, "PXA notice (%lu ms): %s",
             (unsigned long)duration_ms, message != NULL ? message : "");
    copy = (toast_copy_t *)calloc(1, sizeof(*copy));
    if (copy == NULL) return;
    copy->duration_ms = duration_ms == 0 ? 1 : duration_ms;
    snprintf(copy->message, sizeof(copy->message), "%s",
             message != NULL ? message : "");
    if (schedule_on_lvgl(show_toast, copy) != LV_RESULT_OK) free(copy);
}

void pxa_esp_ui_shell_post_app_launch(const char *identity) {
    if (identity == NULL || identity[0] == '\0') return;
    lv_lock();
    snprintf(g_requested_launch_identity, sizeof(g_requested_launch_identity), "%s", identity);
    schedule_launch_update();
    lv_unlock();
}

void pxa_esp_ui_shell_dismiss_app_launch(const char *identity) {
    if (identity == NULL || identity[0] == '\0') return;
    lv_lock();
    if (strcmp(g_requested_launch_identity, identity) == 0) {
        g_requested_launch_identity[0] = '\0';
        schedule_launch_update();
    }
    lv_unlock();
}

void pxa_host_interrupt_launch_animation(void) {
    if (g_requested_launch_identity[0] == '\0' && g_launch_overlay == NULL) return;
    g_requested_launch_identity[0] = '\0';
    close_launch();
}
void pxa_esp_ui_shell_refresh_apps(void) {}

static const lv_font_t *g_product_text_font;
static const lv_font_t *g_product_title_font;
bool pxa_host_set_ui_fallback_fonts(const void *text_font, const void *title_font) {
    if (text_font == NULL || title_font == NULL) return false;
    g_product_text_font = (const lv_font_t *)text_font;
    g_product_title_font = (const lv_font_t *)title_font;
    return true;
}

const lv_font_t *pxa_esp_ui_shell_text_font(void) {
    if (g_product_text_font != NULL) return g_product_text_font;
    return &font_puhui_basic_14_1 != NULL ? &font_puhui_basic_14_1
                                          : LV_FONT_DEFAULT;
}

const lv_font_t *pxa_esp_ui_shell_title_font(void) {
    if (g_product_title_font != NULL) return g_product_title_font;
    return &font_puhui_basic_20_4 != NULL ? &font_puhui_basic_20_4
                                          : LV_FONT_DEFAULT;
}

const lv_font_t *pxa_esp_ui_shell_icon_font(void) {
    return LV_FONT_DEFAULT;
}

#endif

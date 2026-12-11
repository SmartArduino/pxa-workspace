#include "pxa_esp_ui_shell.h"
#include "pxa_esp_card_apps.h"
#include "pxa/pxa_esp_storage.h"
#include "pxa_esp_host.h"
#include "pxa_esp_dialog_layout.h"
#include "pxa_esp_dialog_style.h"
#include "pxa_esp_system_overlay.h"
#include "lvgl.h"
#include <stdlib.h>
#include <string.h>

typedef struct card_dialog {
    struct card_dialog *next;
    uint64_t epoch;
    lv_obj_t *mask,*accept;
    void (*respond)(void *,bool);
    void *context;
    char apps[];
} card_dialog_t;

static card_dialog_t *prompts; /* LVGL lock */

static void deleted(lv_event_t *event) {
    card_dialog_t *dialog=lv_event_get_user_data(event);
    card_dialog_t **link=&prompts;
    while(*link && *link!=dialog)link=&(*link)->next;
    if(*link)*link=dialog->next;
    pxa_esp_system_overlay_remove(dialog->mask);
    if(dialog->respond)dialog->respond(dialog->context,false);
    free(dialog);
}
static void answer(lv_event_t *event) {
    card_dialog_t *dialog=lv_event_get_user_data(event);
    lv_obj_t *button=lv_event_get_current_target(event);
    if(!dialog->respond)return;
    void (*respond)(void *,bool)=dialog->respond;
    dialog->respond=NULL;
    bool accept=button==dialog->accept;
    pxa_esp_system_overlay_remove(dialog->mask);
    lv_obj_set_hidden(dialog->mask,true);
    lv_obj_delete_async(dialog->mask);
    respond(dialog->context,accept);
}
static void show(card_dialog_t *dialog) {
    dialog->next=prompts;prompts=dialog;
    bool zh=pxa_esp_host_locale_is_chinese();
    const char *title=zh?"恢复此卡上的应用":"Restore apps from this card";
    const char *body=zh?"程序将从卡上运行。此设备会单独保存应用数据，并重新请求权限。":
        "Apps will run from the card. This device keeps separate app data and asks for permissions again.";
    const lv_font_t *font=pxa_esp_host_ui_body_font();
    if(!font)font=pxa_esp_ui_shell_text_font();
    const lv_font_t *title_font=pxa_esp_host_ui_title_font();
    if(!title_font)title_font=font;
    lv_display_t *display=lv_display_get_default();
    pxa_esp_dialog_layout_t layout=pxa_esp_dialog_measure(lv_display_get_horizontal_resolution(display),
        lv_display_get_vertical_resolution(display),title,body,dialog->apps,title_font,font,0,7,lv_display_get_dpi(display));
    dialog->mask=lv_obj_create(lv_layer_top());
    pxa_esp_dialog_style_mask(dialog->mask);
    lv_obj_add_event_cb(dialog->mask,deleted,LV_EVENT_DELETE,dialog);
    lv_obj_t *panel=lv_obj_create(dialog->mask);
    pxa_esp_dialog_style_panel(panel);lv_obj_set_size(panel,layout.width,layout.height);
    lv_obj_set_style_pad_all(panel,layout.padding,0);lv_obj_center(panel);
    lv_obj_t *heading=lv_label_create(panel);
    lv_obj_set_width(heading,LV_PCT(100));lv_obj_set_style_text_font(heading,title_font,0);lv_label_set_text(heading,title);
    lv_obj_t *scroll=lv_obj_create(panel);lv_obj_remove_style_all(scroll);
    lv_obj_set_size(scroll,LV_PCT(100),layout.content_height);lv_obj_align(scroll,LV_ALIGN_TOP_LEFT,0,layout.content_top);
    lv_obj_set_scroll_dir(scroll,LV_DIR_VER);pxa_esp_dialog_style_scrollbar(scroll);
    lv_obj_t *text=lv_label_create(scroll);
    lv_obj_set_width(text,LV_PCT(100));lv_obj_set_style_text_font(text,font,0);
    lv_label_set_text_fmt(text,"%s\n\n%s",body,dialog->apps);
    for(unsigned i=0;i<2;++i) {
        lv_obj_t *button=lv_button_create(panel);pxa_esp_dialog_style_button(button,i!=0);
        lv_obj_set_size(button,layout.button_width,layout.button_height);
        lv_obj_align(button,i?LV_ALIGN_BOTTOM_RIGHT:LV_ALIGN_BOTTOM_LEFT,0,0);
        if(i)dialog->accept=button;
        lv_obj_add_event_cb(button,answer,LV_EVENT_CLICKED,dialog);
        lv_obj_t *label=lv_label_create(button);
        lv_label_set_text(label,i?(zh?"恢复":"Restore"):(zh?"取消":"Cancel"));pxa_lvgl_dialog_center_action_label(label);
    }
    pxa_esp_system_overlay_add(dialog->mask);
}

bool pxa_esp_ui_card_prompt(uint64_t epoch,const char *apps,void (*respond)(void *,bool),void *context) {
    card_dialog_t *dialog=calloc(1,sizeof(*dialog)+strlen(apps)+1);
    if(!dialog)return false;
    strcpy(dialog->apps,apps);dialog->respond=respond;dialog->context=context;dialog->epoch=epoch;
    lv_lock();
    pxa_volume_info_t volume;
    bool ready=lv_display_get_default() && pxa_esp_storage_volume(epoch,&volume)==PXA_STATUS_OK &&
               volume.state==PXA_VOLUME_READY && !volume.ambiguous;
    if(ready)show(dialog);
    lv_unlock();
    if(!ready)free(dialog);
    return ready;
}

void pxa_esp_ui_card_dismiss(uint64_t epoch) {
    lv_lock();
    for(card_dialog_t *dialog=prompts;dialog;dialog=dialog->next) {
        if(dialog->epoch==epoch && dialog->respond) {lv_obj_delete(dialog->mask);break;}
    }
    lv_unlock();
}

/* The worker owns this compact, non-modal panel until it finishes. All widget
 * access, including disposal by LVGL, is serialized by the display lock. */
struct pxa_esp_card_progress {
    uint64_t epoch;
    lv_obj_t *mask,*panel,*heading,*detail,*bar,*counter;
    bool finished;
};

static void progress_deleted(lv_event_t *event) {
    pxa_esp_card_progress_t *progress=lv_event_get_user_data(event);
    pxa_esp_system_overlay_remove(progress->mask);
    progress->panel=NULL;
    if(progress->finished)free(progress);
}

static void close_result(lv_event_t *event) {
    pxa_esp_card_progress_t *progress=lv_event_get_user_data(event);
    const uint64_t retry=lv_obj_get_user_data(lv_event_get_current_target(event))?progress->epoch:0;
    lv_obj_delete(progress->mask);
    if(retry)pxa_esp_card_apps_mounted(retry);
}

static lv_obj_t *progress_label(lv_obj_t *parent,const lv_font_t *font) {
    lv_obj_t *label=lv_label_create(parent);
    lv_obj_set_width(label,LV_PCT(100));
    lv_obj_set_style_text_font(label,font,0);
    lv_label_set_text(label,"");
    return label;
}

pxa_esp_card_progress_t *pxa_esp_ui_card_progress_begin(uint64_t epoch) {
    pxa_esp_card_progress_t *progress=calloc(1,sizeof(*progress));
    if(!progress)return NULL;
    progress->epoch=epoch;
    lv_lock();
    if(!lv_display_get_default()) {lv_unlock();free(progress);return NULL;}
    progress->mask=lv_obj_create(lv_layer_top());
    pxa_esp_dialog_style_mask(progress->mask);
    lv_obj_t *panel=lv_obj_create(progress->mask);
    progress->panel=panel;
    pxa_esp_dialog_style_panel(panel);
    lv_obj_set_size(panel,LV_PCT(90),LV_SIZE_CONTENT);
    lv_obj_set_style_max_width(panel,pxa_esp_dialog_px(360),0);
    lv_obj_set_style_pad_all(panel,pxa_esp_dialog_spacing(3),0);
    lv_obj_set_style_pad_row(panel,pxa_esp_dialog_spacing(1),0);
    lv_obj_set_flex_flow(panel,LV_FLEX_FLOW_COLUMN);
    lv_obj_center(panel);
    lv_obj_add_event_cb(progress->mask,progress_deleted,LV_EVENT_DELETE,progress);
    const lv_font_t *font=pxa_esp_host_ui_body_font();
    if(!font)font=pxa_esp_ui_shell_text_font();
    progress->heading=progress_label(panel,font);
    progress->detail=progress_label(panel,font);
    lv_label_set_long_mode(progress->detail,LV_LABEL_LONG_DOT);
    progress->bar=lv_bar_create(panel);
    lv_obj_set_size(progress->bar,LV_PCT(100),pxa_esp_dialog_px(5));
    lv_obj_set_style_bg_color(progress->bar,pxa_esp_dialog_color(PXA_UI_THEME_PRIMARY),LV_PART_INDICATOR);
    progress->counter=progress_label(panel,font);
    lv_obj_set_hidden(progress->bar,true);
    lv_obj_set_hidden(progress->detail,true);
    lv_obj_set_hidden(progress->counter,true);
    lv_label_set_text(progress->heading,pxa_esp_host_locale_is_chinese()?"正在恢复应用":"Restoring apps");
    pxa_esp_system_overlay_add(progress->mask);
    lv_unlock();
    return progress;
}

void pxa_esp_ui_card_progress_update(pxa_esp_card_progress_t *progress,const char *stage,const char *app,
                                     unsigned completed,unsigned total) {
    if(!progress)return;
    lv_lock();
    if(progress->panel) {
        lv_label_set_text(progress->heading,stage);
        lv_obj_set_hidden(progress->detail,!app || !*app);
        if(app && *app)lv_label_set_text(progress->detail,app);
        lv_obj_set_hidden(progress->bar,!total);
        lv_obj_set_hidden(progress->counter,!total);
        if(total) {
            lv_bar_set_range(progress->bar,0,total);
            lv_bar_set_value(progress->bar,completed,LV_ANIM_OFF);
            lv_label_set_text_fmt(progress->counter,"%u / %u",completed,total);
        }
    }
    lv_unlock();
}

void pxa_esp_ui_card_progress_end(pxa_esp_card_progress_t *progress,const char *summary,const char *failure) {
    bool show_toast=summary!=NULL;
    if(progress) {
        lv_lock();
        if(!progress->panel)free(progress);
        else {
            progress->finished=true;
            if(!failure)lv_obj_delete(progress->mask);
            else {
                show_toast=false;
                const bool zh=pxa_esp_host_locale_is_chinese();
                lv_label_set_text(progress->heading,summary);
                lv_obj_set_hidden(progress->detail,false);
                lv_label_set_long_mode(progress->detail,LV_LABEL_LONG_WRAP);
                lv_obj_set_height(progress->detail,LV_SIZE_CONTENT);
                lv_obj_set_style_max_height(progress->detail,lv_display_get_vertical_resolution(lv_display_get_default())/3,0);
                lv_obj_set_scrollable(progress->detail,true);
                lv_obj_set_scroll_dir(progress->detail,LV_DIR_VER);
                lv_label_set_text(progress->detail,failure);
                lv_obj_set_hidden(progress->bar,true);
                lv_obj_set_hidden(progress->counter,true);
                lv_obj_t *row=lv_obj_create(progress->panel);
                lv_obj_remove_style_all(row);
                lv_obj_set_size(row,LV_PCT(100),LV_SIZE_CONTENT);
                lv_obj_set_flex_flow(row,LV_FLEX_FLOW_ROW);
                lv_obj_set_style_pad_column(row,pxa_esp_dialog_spacing(2),0);
                for(unsigned i=0;i<2;++i) {
                    lv_obj_t *button=lv_button_create(row);
                    pxa_esp_dialog_style_button(button,i!=0);
                    lv_obj_set_flex_grow(button,1);
                    lv_obj_set_height(button,pxa_esp_dialog_px(36));
                    lv_obj_set_user_data(button,i?progress:NULL);
                    lv_obj_add_event_cb(button,close_result,LV_EVENT_CLICKED,progress);
                    lv_obj_t *label=lv_label_create(button);
                    lv_label_set_text(label,i?(zh?"重试":"Retry"):(zh?"关闭":"Close"));
                    pxa_lvgl_dialog_center_action_label(label);
                }
            }
        }
        lv_unlock();
    }
    if(show_toast)pxa_esp_ui_shell_post_toast(failure?failure:summary,3500);
}

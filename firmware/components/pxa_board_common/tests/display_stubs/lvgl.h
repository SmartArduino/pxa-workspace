#pragma once
#include <cstdint>

enum { LV_COLOR_FORMAT_RGB565, LV_DISPLAY_RENDER_MODE_PARTIAL, LV_DISPLAY_RENDER_MODE_DIRECT,
       LV_EVENT_RENDER_START, LV_EVENT_FLUSH_START, LV_EVENT_RENDER_READY, LV_EVENT_DELETE,
       LV_EVENT_ALL, LV_DEF_REFR_PERIOD = 16 };
struct lv_area_t { int x1, y1, x2, y2; };
struct lv_event_t { int code; void* data; void* param; };
struct lv_timer_t { void (*call)(lv_timer_t*); void* data; };
struct lv_draw_buf_t { struct { unsigned stride; } header; uint8_t* data; unsigned data_size; };
struct lv_display_t {
    int mode, invalidations;
    lv_draw_buf_t buffer;
    void (*event)(lv_event_t*);
    void* data;
};
inline lv_timer_t timer;
inline lv_timer_t* lv_timer_create(void (*call)(lv_timer_t*), int, void* data) {
    timer = {call, data};
    return &timer;
}
inline void lv_timer_delete(lv_timer_t* t) { *t = {}; }
inline void* lv_timer_get_user_data(lv_timer_t* t) { return t->data; }
inline lv_display_t* lv_display_get_screen_active(lv_display_t* d) { return d; }
inline void lv_obj_invalidate(lv_display_t* d) { ++d->invalidations; }
inline bool lv_display_add_event_cb(lv_display_t* d, void (*cb)(lv_event_t*), int, void* data) {
    d->event = cb;
    d->data = data;
    return true;
}
inline int lv_event_get_code(lv_event_t* e) { return e->code; }
inline void* lv_event_get_user_data(lv_event_t* e) { return e->data; }
inline void* lv_event_get_param(lv_event_t* e) { return e->param; }
inline int lv_area_get_width(const lv_area_t* a) { return a->x2 - a->x1 + 1; }
inline int lv_area_get_height(const lv_area_t* a) { return a->y2 - a->y1 + 1; }
inline int lv_display_get_offset_x(lv_display_t*) { return 10; }
inline int lv_display_get_offset_y(lv_display_t*) { return 20; }
inline int lv_display_get_horizontal_resolution(lv_display_t*) { return 4; }
inline int lv_display_get_vertical_resolution(lv_display_t*) { return 2; }
inline int lv_display_get_color_format(lv_display_t*) { return LV_COLOR_FORMAT_RGB565; }
inline int lv_display_get_render_mode(lv_display_t* d) { return d->mode; }
inline lv_draw_buf_t* lv_display_get_buf_active(lv_display_t* d) { return &d->buffer; }

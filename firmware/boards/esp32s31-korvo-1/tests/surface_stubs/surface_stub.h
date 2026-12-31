#pragma once
// Just enough of ESP-IDF, FreeRTOS and LVGL to run the Surface presenter on
// the host. The functions without a body are the ones the test controls.
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>

using esp_err_t = int;
#define ESP_OK 0
template <typename... Args> void IgnoreLog(const Args&...) {}
#define ESP_LOGI(tag, ...) IgnoreLog(tag, __VA_ARGS__)
#define ESP_LOGW(tag, ...) IgnoreLog(tag, __VA_ARGS__)
#define ESP_LOGE(tag, ...) IgnoreLog(tag, __VA_ARGS__)
int64_t esp_timer_get_time();

#define MALLOC_CAP_SPIRAM 1
#define MALLOC_CAP_DMA 2
#define MALLOC_CAP_8BIT 4
inline void* heap_caps_malloc(size_t size, uint32_t) { return std::malloc(size); }
inline void* heap_caps_aligned_alloc(size_t align, size_t size, uint32_t) {
    return std::aligned_alloc(align, (size + align - 1) / align * align);
}
inline void heap_caps_free(void* pointer) { std::free(pointer); }

using TickType_t = uint32_t;
using BaseType_t = int;
using UBaseType_t = unsigned;
using TaskHandle_t = void*;
using SemaphoreHandle_t = void*;
using TaskFunction_t = void (*)(void*);
#define pdTRUE 1
#define pdPASS 1
#define portMAX_DELAY UINT32_MAX
#define pdMS_TO_TICKS(ms) (ms)
uint32_t ulTaskNotifyTake(BaseType_t, TickType_t);
void xTaskNotifyGive(TaskHandle_t);
inline BaseType_t xSemaphoreTake(SemaphoreHandle_t, TickType_t) { return pdTRUE; }
inline void vTaskDelay(TickType_t) {}
inline BaseType_t xTaskCreatePinnedToCore(TaskFunction_t, const char*, uint32_t, void*,
                                          UBaseType_t, TaskHandle_t* task, BaseType_t) {
    static int handle;
    *task = &handle;
    return pdPASS;
}

using lv_coord_t = int32_t;
struct lv_area_t { int32_t x1, y1, x2, y2; };
struct lv_color32_t { uint8_t blue, green, red, alpha; };
struct lv_draw_buf_t { uint8_t* data; };
struct lv_display_t { lv_draw_buf_t* active; };
struct lv_timer_t { bool paused; };
struct lv_obj_t {};
bool lvgl_port_lock(uint32_t);
void lvgl_port_unlock();
lv_obj_t* lv_display_get_screen_active(lv_display_t*);
lv_timer_t* lv_display_get_refr_timer(lv_display_t*);
void lv_obj_invalidate(lv_obj_t*);
void lv_obj_invalidate_area(const lv_obj_t*, const lv_area_t*);
inline lv_draw_buf_t* lv_display_get_buf_active(lv_display_t* display) { return display->active; }
inline void lv_timer_pause(lv_timer_t* timer) { timer->paused = true; }
inline void lv_timer_resume(lv_timer_t* timer) { timer->paused = false; }

using esp_lcd_panel_handle_t = void*;
esp_err_t esp_lcd_rgb_panel_get_frame_buffer(esp_lcd_panel_handle_t, uint32_t, void**, void**, void**);
inline esp_err_t esp_lcd_panel_draw_bitmap(esp_lcd_panel_handle_t, int, int, int, int, const void*) {
    return ESP_OK;
}

using ppa_client_handle_t = void*;
enum {
    PPA_OPERATION_SRM, PPA_OPERATION_BLEND, PPA_OPERATION_FILL, PPA_DATA_BURST_LENGTH_128,
    PPA_SRM_COLOR_MODE_RGB565, PPA_SRM_ROTATION_ANGLE_0, PPA_TRANS_MODE_BLOCKING,
    PPA_FILL_COLOR_MODE_RGB565, PPA_BLEND_COLOR_MODE_RGB565, PPA_BLEND_COLOR_MODE_ARGB8888,
    PPA_ALPHA_NO_CHANGE,
};
struct ppa_client_config_t { int oper_type, max_pending_trans_num, data_burst_length; };
struct ppa_srm_oper_config_t {
    struct {
        const void* buffer;
        uint32_t pic_w, pic_h, block_w, block_h, block_offset_x, block_offset_y;
        int srm_cm;
    } in;
    struct {
        void* buffer;
        uint32_t buffer_size, pic_w, pic_h, block_offset_x, block_offset_y;
        int srm_cm;
    } out;
    int rotation_angle;
    float scale_x, scale_y;
    int mode;
};
struct color_pixel_argb8888_data_t { uint8_t b, g, r, a; };
struct ppa_fill_oper_config_t {
    struct {
        void* buffer;
        size_t buffer_size;
        uint32_t pic_w, pic_h, block_offset_x, block_offset_y;
        int fill_cm;
    } out;
    uint32_t fill_block_w, fill_block_h;
    color_pixel_argb8888_data_t fill_argb_color;
    int mode;
};
struct ppa_blend_input_t {
    const void* buffer;
    uint32_t pic_w, pic_h, block_w, block_h;
    int blend_cm;
};
struct ppa_blend_oper_config_t {
    ppa_blend_input_t in_bg, in_fg;
    struct {
        void* buffer;
        size_t buffer_size;
        uint32_t pic_w, pic_h;
        int blend_cm;
    } out;
    int bg_alpha_update_mode, fg_alpha_update_mode, mode;
};
inline esp_err_t ppa_register_client(const ppa_client_config_t*, ppa_client_handle_t* client) {
    static int handle;
    *client = &handle;
    return ESP_OK;
}
esp_err_t ppa_do_scale_rotate_mirror(ppa_client_handle_t, const ppa_srm_oper_config_t*);
inline esp_err_t ppa_do_fill(ppa_client_handle_t, const ppa_fill_oper_config_t*) { return ESP_OK; }
// The presenter falls back to the CPU when a blend is refused.
inline esp_err_t ppa_do_blend(ppa_client_handle_t, const ppa_blend_oper_config_t*) { return -1; }

inline void pxa_board_performance_note_frame() {}
inline void pxa_board_performance_draw_rgb565(uint16_t*, int, int, int, int, int, int, int, bool) {}
using gpio_num_t = int;
#define GPIO_NUM_NC (-1)

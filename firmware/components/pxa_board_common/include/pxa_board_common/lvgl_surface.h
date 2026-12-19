#pragma once

#include <atomic>
#include <lvgl.h>
#include <pxa_board_common/surface_rgb565.h>

namespace pxa_board_common {

// Optional fixed-orientation presenter. One instance per product, with the
// display's lifetime. Attach on the LVGL owner thread or under both locks.
// The panel driver retains its flush callback, DMA queue and completion ISR.
class LvglSurface {
public:
    bool Attach(lv_display_t* display) {
        if (!display || display_ || lv_display_get_color_format(display) != LV_COLOR_FORMAT_RGB565)
            return false;
        display_ = display;
        timer_ = lv_timer_create([](lv_timer_t* timer) {
            auto* self = static_cast<LvglSurface*>(lv_timer_get_user_data(timer));
            if (self->dirty_.exchange(false, std::memory_order_acquire))
                lv_obj_invalidate(lv_display_get_screen_active(self->display_));
        }, LV_DEF_REFR_PERIOD, this);
        if (!timer_ || !lv_display_add_event_cb(display, OnEvent, LV_EVENT_ALL, this)) {
            if (timer_) lv_timer_delete(timer_);
            display_ = nullptr;
            return false;
        }
        pxa_esp_surface_set_frame_ready_callback([](void* context) {
            static_cast<LvglSurface*>(context)->dirty_.store(true, std::memory_order_release);
        }, this);
        return true;
    }

private:
    static void OnEvent(lv_event_t* event) {
        auto* self = static_cast<LvglSurface*>(lv_event_get_user_data(event));
        switch (lv_event_get_code(event)) {
        case LV_EVENT_RENDER_START:
            self->acquired_ = pxa_esp_surface_acquire_latest(&self->frame_);
            break;
        case LV_EVENT_FLUSH_START:
            if (self->acquired_)
                self->Compose(*static_cast<const lv_area_t*>(lv_event_get_param(event)));
            break;
        case LV_EVENT_RENDER_READY:
            self->Release();
            break;
        case LV_EVENT_DELETE:
            pxa_esp_surface_set_frame_ready_callback(nullptr, nullptr);
            self->Release();
            lv_timer_delete(self->timer_);
            self->display_ = nullptr;
            break;
        default:
            break;
        }
    }

    void Release() {
        if (acquired_) pxa_esp_surface_release_frame(frame_.lease);
        acquired_ = false;
    }

    void Compose(const lv_area_t& area) {
        // FLUSH_START precedes the port's byte swap. Partial buffers start at
        // the tile origin. Direct buffers start at the framebuffer origin.
        const auto* buffer = lv_display_get_buf_active(display_);
        const int x = area.x1 - lv_display_get_offset_x(display_);
        const int y = area.y1 - lv_display_get_offset_y(display_);
        const int w = lv_area_get_width(&area), h = lv_area_get_height(&area);
        if (!buffer || !buffer->data || x < 0 || y < 0 || w <= 0 || h <= 0) return;
        const size_t stride = buffer->header.stride / sizeof(uint16_t);
        const bool partial = lv_display_get_render_mode(display_) == LV_DISPLAY_RENDER_MODE_PARTIAL;
        const size_t offset = partial ? 0 : size_t(y) * stride + x;
        if ((buffer->header.stride & 1) || stride < size_t(w) ||
            (!partial && size_t(x) + w > stride) ||
            offset + size_t(h - 1) * stride + w > buffer->data_size / sizeof(uint16_t))
            return;
        pxa::board::ComposeSurfaceRgb565(lv_display_get_horizontal_resolution(display_),
            lv_display_get_vertical_resolution(display_), frame_,
            reinterpret_cast<uint16_t*>(buffer->data) + offset, x, y, w, h, stride);
    }

    lv_display_t* display_ = nullptr;
    lv_timer_t* timer_ = nullptr;
    std::atomic<bool> dirty_{false};
    pxa_esp_surface_frame_t frame_{};
    bool acquired_ = false;
};

}  // namespace pxa_board_common

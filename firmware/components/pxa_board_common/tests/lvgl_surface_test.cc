#include <pxa_board_common/lvgl_surface.h>
#include <cassert>

namespace {
pxa_esp_surface_frame_ready_fn notify;
void* context;
int acquired, released;
uint16_t pixels[] = {1, 2, 3, 4, 5, 6, 7, 8};
}

extern "C" void pxa_esp_surface_set_frame_ready_callback(pxa_esp_surface_frame_ready_fn fn, void* ctx) {
    notify = fn;
    context = ctx;
}
extern "C" bool pxa_esp_surface_acquire_latest(pxa_esp_surface_frame_t* frame) {
    ++acquired;
    frame->pixels = reinterpret_cast<uint8_t*>(pixels);
    frame->width = 4;
    frame->height = 2;
    frame->stride_bytes = 8;
    frame->visible = 1;
    frame->format = PXA_SURFACE_FORMAT_RGB565;
    frame->lease = acquired;
    return true;
}
extern "C" void pxa_esp_surface_release_frame(uint64_t lease) {
    ++released;
    assert(lease == unsigned(released));
}

int main() {
    pxa_board_common::LvglSurface presenter;
    lv_display_t display{};
    assert(!presenter.Attach(nullptr));
    assert(presenter.Attach(&display));
    assert(!presenter.Attach(&display));
    notify(context);
    notify(context);
    timer.call(&timer);
    timer.call(&timer);
    assert(display.invalidations == 1);
    auto send = [&](int code, lv_area_t area = {}) {
        lv_event_t event{code, display.data, &area};
        display.event(&event);
    };
    uint16_t destination[10]{};
    display.mode = LV_DISPLAY_RENDER_MODE_PARTIAL;
    display.buffer = {{6}, reinterpret_cast<uint8_t*>(destination), 12};
    send(LV_EVENT_RENDER_START);
    send(LV_EVENT_FLUSH_START, {11, 20, 12, 21});
    assert(destination[0] == 2 && destination[1] == 3 && !destination[2]);
    assert(destination[3] == 6 && destination[4] == 7 && !destination[5]);
    send(LV_EVENT_FLUSH_START, {13, 21, 13, 21});
    assert(destination[0] == 8 && acquired == 1 && !released);
    send(LV_EVENT_RENDER_READY);
    assert(released == 1);
    display.mode = LV_DISPLAY_RENDER_MODE_DIRECT;
    display.buffer.header.stride = 10;
    send(LV_EVENT_RENDER_START);
    send(LV_EVENT_FLUSH_START, {11, 21, 12, 21}); // undersized buffer
    assert(!destination[6] && !destination[7]);
    display.buffer.data_size = sizeof(destination);
    send(LV_EVENT_FLUSH_START, {11, 21, 12, 21});
    assert(destination[6] == 6 && destination[7] == 7 && !destination[8]);
    send(LV_EVENT_DELETE);
    assert(acquired == 2 && released == 2 && !notify && !timer.call);
}

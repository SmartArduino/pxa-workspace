// Runs the Surface presenter against an LVGL model that redraws only what was
// invalidated, as the RGB panel's direct render mode does.
#include "../src/esp32s31_korvo_1_pxa_surface.cc"

#include <cassert>
#include <cstdio>
#include <vector>

namespace {

constexpr int kWidth = KORVO_DISPLAY_WIDTH;
constexpr int kHeight = KORVO_DISPLAY_HEIGHT;
constexpr uint16_t kBackground = 0x1234;
constexpr uint16_t kStale = 0xdead;

std::vector<uint16_t> buffers[3];
std::vector<uint16_t> memory;  // What PSRAM holds while the cache is dirty.
lv_draw_buf_t draw_buffer;
lv_display_t display{&draw_buffer};
lv_obj_t screen;
lv_timer_t refresh_timer;
std::vector<lv_area_t> invalid;
int64_t now_us;
int refused_locks, whole_screen_invalidations, ppa_copies;
bool notified;
struct Idle {};

pxa_esp_surface_frame_t frame{};
bool has_surface;

uint16_t* Target() { return buffers[1].data(); }
uint16_t Pixel(int x, int y) { return Target()[y * kWidth + x]; }

// One LVGL refresh, with the hardware's REFR_START step and final flush.
korvo_pxa_surface::ComposedFrameInfo Refresh() {
    if (!invalid.empty()) {
        const lv_area_t* exposed = nullptr;
        const size_t count = korvo_pxa_surface::ExposedAreas(&exposed);
        invalid.insert(invalid.end(), exposed, exposed + count);
    }
    for (const auto& area : invalid) {
        assert(area.x1 >= 0 && area.y1 >= 0 && area.x2 < kWidth && area.y2 < kHeight);
        for (int y = area.y1; y <= area.y2; ++y)
            std::fill_n(Target() + y * kWidth + area.x1, area.x2 - area.x1 + 1, kBackground);
    }
    invalid.clear();
    return korvo_pxa_surface::ComposeFrame(reinterpret_cast<uint8_t*>(Target()));
}

void InvalidateAll() { invalid.push_back({0, 0, kWidth - 1, kHeight - 1}); }

template <typename Pixel>
void SetSurface(const std::vector<Pixel>& pixels, int width, int height, uint16_t format,
                uint32_t flags) {
    assert(pixels.size() == size_t(width) * height);
    const uint64_t id = frame.frame_id + 1;
    frame = {};
    frame.frame_id = id;
    frame.pixels = reinterpret_cast<const uint8_t*>(pixels.data());
    frame.width = width;
    frame.height = height;
    frame.stride_bytes = width * sizeof(Pixel);
    frame.format = format;
    frame.flags = flags;
    frame.visible = 1;
    has_surface = true;
}

struct Plane {
    std::vector<uint16_t> colors;
    std::vector<uint8_t> alpha;
    void Attach(pxa_esp_surface_ui_alpha_plane_t& plane, int x, int y, int width, int height,
                uint8_t coverage) {
        colors.assign(size_t(width) * height, 0);
        alpha.assign(size_t(width) * height, coverage);
        plane.pixels = colors.data();
        plane.alpha = alpha.data();
        plane.pixel_stride_bytes = width * 2;
        plane.alpha_stride_bytes = width;
        plane.x = x;
        plane.y = y;
        plane.width = width;
        plane.height = height;
        plane.opacity = 255;
        plane.visible = 1;
        plane.revision = 1;
    }
};

void Present() {
    notified = true;
    try { korvo_pxa_surface::PresenterTask(nullptr); } catch (const Idle&) {}
}

// The PPA drops cached pixels from every output row it touches.
void NarrowSurfaceKeepsItsNeighbours() {
    const std::vector<uint16_t> pixels(320 * 240, 0x07e0);
    SetSurface(pixels, 320, 240, PXA_SURFACE_FORMAT_RGB565, PXA_SURFACE_FLAG_HOST_PRODUCED);
    std::fill(memory.begin(), memory.end(), kStale);
    InvalidateAll();
    assert(Refresh().modified_pixels);
    assert(Pixel(79, 0) == kBackground && Pixel(720, 479) == kBackground);
    assert(Pixel(80, 0) == 0x07e0 && Pixel(719, 479) == 0x07e0);
    assert(ppa_copies == 0);

    const std::vector<uint16_t> wide(800 * 400, 0xf800);
    SetSurface(wide, 800, 400, PXA_SURFACE_FORMAT_RGB565, PXA_SURFACE_FLAG_HOST_PRODUCED);
    InvalidateAll();
    (void)Refresh();
    assert(ppa_copies == 1);
    assert(Pixel(0, 39) == kBackground && Pixel(0, 40) == 0xf800 && Pixel(799, 439) == 0xf800);
}

// A translucent overlay beside the Surface has to look the same every frame.
void OverlayBesideSurfaceIsStable() {
    const std::vector<uint16_t> pixels(640 * 360, 0xffff);
    SetSurface(pixels, 640, 360, PXA_SURFACE_FORMAT_RGB565, PXA_SURFACE_FLAG_GUEST_MAPPED);
    Plane plane;
    plane.Attach(frame.system_alpha_plane, -10, -10, 700, 100, 64);
    InvalidateAll();
    (void)Refresh();
    const uint16_t outside = Pixel(5, 5), left = Pixel(40, 80), inside = Pixel(100, 80);
    assert(outside != kBackground && left == outside && inside != 0xffff);
    assert(Pixel(700, 5) == kBackground && Pixel(5, 95) == kBackground);
    for (int i = 0; i < 16; ++i) {
        // A Surface-only update asks LVGL for a single pixel.
        invalid.push_back({80, 60, 80, 60});
        ++frame.frame_id;
        (void)Refresh();
        assert(Pixel(5, 5) == outside && Pixel(40, 80) == left && Pixel(100, 80) == inside);
        assert(Pixel(700, 5) == kBackground && Pixel(5, 95) == kBackground);
    }
    // Taking the overlay away clears the pixels it had covered.
    frame.system_alpha_plane = {};
    invalid.push_back({80, 60, 80, 60});
    (void)Refresh();
    assert(Pixel(5, 5) == kBackground && Pixel(40, 80) == kBackground);
    assert(Pixel(100, 80) == 0xffff);
    assert(korvo_pxa_surface::ExposedAreas(nullptr) == 0);

    // An opaque UI region keeps LVGL's pixels inside the Surface as well.
    plane.Attach(frame.system_alpha_plane, 80, 60, 640, 360, 64);
    frame.opaque_ui_region_count = 1;
    frame.opaque_ui_regions[0].x = 10;
    frame.opaque_ui_regions[0].y = 10;
    frame.opaque_ui_regions[0].width = 20;
    frame.opaque_ui_regions[0].height = 20;
    InvalidateAll();
    for (int i = 0; i < 4; ++i) {
        (void)Refresh();
        assert(Pixel(95, 75) == outside && Pixel(200, 200) == inside);
        invalid.push_back({80, 60, 80, 60});
    }
    invalid.clear();
}

void TranslucentSurfaceIsDrawn() {
    std::vector<uint32_t> pixels(400 * 240, 0);
    pixels[0] = 0xff0000ff;        // Opaque blue.
    pixels[1] = 0x80808080;        // Half white.
    pixels[2] = 0xffffffff;        // Under the opaque UI region.
    SetSurface(pixels, 400, 240, PXA_SURFACE_FORMAT_ARGB8888_PREMULTIPLIED, 0);
    frame.opaque_ui_region_count = 1;
    frame.opaque_ui_regions[0].x = 2;
    frame.opaque_ui_regions[0].width = 1;
    frame.opaque_ui_regions[0].height = 1;
    const uint16_t half =
        pxa_esp_surface_blend_premultiplied_pixel(kBackground, 0x80808080);
    InvalidateAll();
    for (int i = 0; i < 4; ++i) {
        assert(Refresh().modified_pixels);
        // 2x, over a background that LVGL redraws each time.
        assert(Pixel(0, 0) == 0x001f && Pixel(1, 1) == 0x001f);
        assert(Pixel(2, 0) == half && Pixel(3, 1) == half);
        assert(Pixel(4, 0) == kBackground && Pixel(5, 1) == kBackground);
        assert(Pixel(6, 0) == kBackground && Pixel(799, 479) == kBackground);
        invalid.push_back({0, 0, 0, 0});
    }
    invalid.clear();
}

// Nothing else wakes the presenter once the last App is gone.
void BusyLvglDoesNotKeepDirectScanout() {
    const std::vector<uint16_t> pixels(800 * 480, 0x07e0);
    SetSurface(pixels, 800, 480, PXA_SURFACE_FORMAT_RGB565, PXA_SURFACE_FLAG_GUEST_MAPPED);
    Present();
    assert(korvo_pxa_surface::DirectScanoutActive() && refresh_timer.paused);
    has_surface = false;
    refused_locks = 1;
    Present();
    assert(!korvo_pxa_surface::DirectScanoutActive() && !refresh_timer.paused);
    assert(whole_screen_invalidations == 1);

    // The same for a Surface that LVGL composes.
    const std::vector<uint16_t> small(640 * 360, 0x07e0);
    SetSurface(small, 640, 360, PXA_SURFACE_FORMAT_RGB565, PXA_SURFACE_FLAG_GUEST_MAPPED);
    invalid.clear();
    refused_locks = 1;
    Present();
    assert(!invalid.empty());
}

}  // namespace

int64_t esp_timer_get_time() { return now_us += 10; }
bool lvgl_port_lock(uint32_t) {
    if (refused_locks == 0) return true;
    --refused_locks;
    return false;
}
void lvgl_port_unlock() {}
lv_obj_t* lv_display_get_screen_active(lv_display_t*) { return &screen; }
lv_timer_t* lv_display_get_refr_timer(lv_display_t*) { return &refresh_timer; }
void lv_obj_invalidate(lv_obj_t*) { ++whole_screen_invalidations; }
void lv_obj_invalidate_area(const lv_obj_t*, const lv_area_t* area) { invalid.push_back(*area); }
void xTaskNotifyGive(TaskHandle_t) { notified = true; }
uint32_t ulTaskNotifyTake(BaseType_t, TickType_t wait) {
    if (notified) {
        notified = false;
        return 1;
    }
    if (wait != portMAX_DELAY) return 0;
    throw Idle{};
}
esp_err_t esp_lcd_rgb_panel_get_frame_buffer(esp_lcd_panel_handle_t, uint32_t count, void** first,
                                             void** second, void** third) {
    assert(count == 3);
    *first = buffers[0].data();
    *second = buffers[1].data();
    *third = buffers[2].data();
    return ESP_OK;
}
esp_err_t ppa_do_scale_rotate_mirror(ppa_client_handle_t, const ppa_srm_oper_config_t* config) {
    auto* const output = static_cast<uint16_t*>(config->out.buffer);
    const auto* const input = static_cast<const uint16_t*>(config->in.buffer);
    const int scale = int(config->scale_x);
    const int width = int(config->in.block_w) * scale, height = int(config->in.block_h) * scale;
    const size_t first_row = size_t(config->out.block_offset_y) * kWidth;
    std::memcpy(output + first_row, memory.data() + first_row, size_t(height) * kWidth * 2);
    for (int y = 0; y < height; ++y)
        for (int x = 0; x < width; ++x)
            output[first_row + size_t(y) * kWidth + config->out.block_offset_x + x] =
                input[size_t(y / scale) * config->in.pic_w + x / scale];
    ++ppa_copies;
    return ESP_OK;
}

extern "C" {
bool pxa_esp_surface_get_present_info(pxa_esp_surface_present_info_t* info) {
    if (!has_surface) return false;
    *info = {};
    info->width = frame.width;
    info->height = frame.height;
    info->x = frame.x;
    info->y = frame.y;
    info->format = frame.format;
    info->visible = 1;
    return true;
}
bool pxa_esp_surface_composition_required(void) { return false; }
bool pxa_esp_surface_acquire_latest_for_composition(pxa_esp_surface_frame_t* output) {
    if (has_surface) *output = frame;
    return has_surface;
}
bool pxa_esp_surface_acquire_latest_native_for_direct(pxa_esp_surface_frame_t* output) {
    return pxa_esp_surface_acquire_latest_for_composition(output);
}
bool pxa_esp_surface_materialize_frame(pxa_esp_surface_frame_t*) { return false; }
void pxa_esp_surface_release_frame(uint64_t) {}
void pxa_esp_surface_note_panel_presented(uint64_t, uint64_t, uint32_t, uint64_t) {}
bool pxa_esp_game_render_set_scale_profile(uint8_t, uint8_t) { return true; }
void pxa_esp_surface_set_frame_ready_callback(pxa_esp_surface_frame_ready_fn, void*) {}
void pxa_esp_surface_set_fill_bands_callback(pxa_esp_surface_fill_bands_fn, void*) {}
}

int main() {
    for (auto& buffer : buffers) buffer.assign(size_t(kWidth) * kHeight, 0);
    memory.assign(size_t(kWidth) * kHeight, kStale);
    draw_buffer.data = reinterpret_cast<uint8_t*>(Target());
    std::atomic<uint32_t> frame_done{0};
    int panel = 0, semaphore = 0;
    assert(korvo_pxa_surface::Install(&display, &panel, &semaphore, &frame_done,
                                      [](bool, void*, void*, void*) { return true; }, nullptr));
    NarrowSurfaceKeepsItsNeighbours();
    OverlayBesideSurfaceIsStable();
    TranslucentSurfaceIsDrawn();
    BusyLvglDoesNotKeepDirectScanout();
    std::puts("Korvo Surface composition tests passed");
}

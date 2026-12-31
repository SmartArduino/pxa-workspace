#include "esp_mosaico_pxa_surface.h"
#include "esp_mosaico_refresh.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <driver/ppa.h>
#include <esp_lv_adapter.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/idf_additions.h>
#include <pxa/pxa_esp_surface.h>
#include <pxa/pxa_surface_transform.h>
#include <pxa_render_accel.h>

#include "esp_mosaico_config.h"
#include "esp_mosaico_transfer.h"

namespace mosaico_pxa_surface {
namespace {

lv_display_t* g_display = nullptr;
TaskHandle_t g_presenter = nullptr;
TaskHandle_t g_raster = nullptr;
std::atomic<uint32_t> g_raster_us{0};
DirectPresenter g_direct_presenter = nullptr;
void* g_direct_context = nullptr;
lv_area_t g_last_present_area = {};
bool g_has_last_present_area = false;
ppa_client_handle_t g_ppa_srm = nullptr;
void InitializeAcceleration() {
    const ppa_client_config_t srm = {
        .oper_type = PPA_OPERATION_SRM, .max_pending_trans_num = 1,
        .data_burst_length = PPA_DATA_BURST_LENGTH_128,
    };
    if (ppa_register_client(&srm, &g_ppa_srm) != ESP_OK) g_ppa_srm = nullptr;
    ESP_LOGI("mosaico_surface", "Raster cores=1+0 outside UI lock; presenter core=1 priority=5; PPA 1x copy/swap=%d; shared GameRender acceleration",
             g_ppa_srm != nullptr);
}

template <typename Surface>
bool ResolveSurfaceArea(const Surface& info, lv_area_t* area) {
    if (!info.visible || !info.width || !info.height) return false;
    uint8_t scale = pxa_surface_fit_scale(info.width, info.height,
        mosaico_board::kWidth, mosaico_board::kHeight);
    if (scale == 0) scale = 1;
    const int32_t width = info.width * scale;
    const int32_t height = info.height * scale;
    int32_t x = info.x, y = info.y;
    if (x == 0 && y == 0 &&
        (width < mosaico_board::kWidth || height < mosaico_board::kHeight)) {
        x = (mosaico_board::kWidth - width) / 2;
        y = (mosaico_board::kHeight - height) / 2;
    }
    if (x >= mosaico_board::kWidth || y >= mosaico_board::kHeight) return false;
    *area = {std::max<int32_t>(0, x), std::max<int32_t>(0, y),
        std::min<int32_t>(mosaico_board::kWidth, x + width) - 1,
        std::min<int32_t>(mosaico_board::kHeight, y + height) - 1};
    return mosaico_board::ValidDisplayArea(*area);
}

bool ResolvePresentArea(lv_area_t* area) {
    pxa_esp_surface_present_info_t info;
    return pxa_esp_surface_get_present_info(&info) && ResolveSurfaceArea(info, area);
}

void InvalidateSurface() {
    lv_obj_t* screen = lv_display_get_screen_active(g_display);
    lv_area_t area;
    // Trusted/alpha composition can extend beyond the Surface bounds.
    if (!pxa_esp_surface_composition_required() && ResolvePresentArea(&area)) {
        if (g_has_last_present_area &&
            (area.x1 != g_last_present_area.x1 || area.y1 != g_last_present_area.y1 ||
             area.x2 != g_last_present_area.x2 || area.y2 != g_last_present_area.y2))
            lv_obj_invalidate_area(screen, &g_last_present_area);
        lv_obj_invalidate_area(screen, &area);
        g_last_present_area = area;
        g_has_last_present_area = true;
    } else {
        lv_obj_invalidate(screen);
        g_has_last_present_area = false;
    }
}

void FrameReady(void*) {
    if (g_presenter != nullptr) xTaskNotifyGive(g_presenter);
}

void RasterReady(void*) {
    if (g_raster != nullptr) xTaskNotifyGive(g_raster);
}

void Raster(void*) {
    for (;;) {
        (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        const int64_t started = esp_timer_get_time();
        if (pxa_esp_surface_prepare_latest_raster())
            g_raster_us.store(esp_timer_get_time() - started, std::memory_order_relaxed);
        // A queued draw may have been blocked by a pending pixel buffer.
        FrameReady(nullptr);
    }
}

void Presenter(void*) {
    for (;;) {
        (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        // GuestMapped apps submit pixels and native text in adjacent calls.
        // Let that short burst finish before taking the UI lock, so one frame
        // is composed with its matching alpha plane instead of twice.
        vTaskDelay(1);
        (void)ulTaskNotifyTake(pdTRUE, 0);
        // Startup builds the reference UI under this lock. Wait for the owner
        // instead of reporting an expected timeout every 100 ms. Notifications
        // coalesce while blocked, so the newest surface is presented next.
        while (esp_lv_adapter_lock(-1) != ESP_OK) vTaskDelay(1);
        lv_lock();
        const bool presented = g_direct_presenter != nullptr &&
            mosaico_board::PresentAndAcknowledgeRefresh(g_display, []() {
                return g_direct_presenter(g_direct_context);
            });
        if (presented) {
            g_has_last_present_area = ResolvePresentArea(&g_last_present_area);
        } else {
            InvalidateSurface();
        }
        lv_unlock();
        esp_lv_adapter_unlock();
        // Releasing the lease frees a buffer for double-buffered applications.
        if (presented && pxa_esp_surface_has_pending_raster_draw()) RasterReady(nullptr);
    }
}

template <bool Panel>
uint16_t PixelOrder565(uint16_t value) {
    if constexpr (Panel) return __builtin_bswap16(value);
    return value;
}

template <bool Panel = true>
void ComposePlaneArea(const pxa_esp_surface_ui_alpha_plane_t& plane,
                      const lv_area_t& area, uint8_t* pixels, uint32_t stride) {
    if (!plane.visible || !plane.opacity || !plane.pixels || !plane.alpha) return;
    const int32_t left = std::max<int32_t>(area.x1, plane.x);
    const int32_t top = std::max<int32_t>(area.y1, plane.y);
    const int32_t right = std::min<int32_t>(area.x2 + 1, plane.x + plane.width);
    const int32_t bottom = std::min<int32_t>(area.y2 + 1, plane.y + plane.height);
    for (int32_t y = top; y < bottom && left < right; ++y) {
        auto* row = reinterpret_cast<uint16_t*>(pixels + (y - area.y1) * stride);
        const auto* colors = reinterpret_cast<const uint16_t*>(
            reinterpret_cast<const uint8_t*>(plane.pixels) +
            (y - plane.y) * plane.pixel_stride_bytes);
        const uint8_t* alpha = plane.alpha + (y - plane.y) * plane.alpha_stride_bytes;
        for (int32_t x = left; x < right; ++x) {
            const uint8_t a = alpha[x - plane.x];
            if (a == 0) continue;
            const uint16_t source = colors[x - plane.x];
            row[x - area.x1] = PixelOrder565<Panel>(a == 255 && plane.opacity == 255
                ? source : pxa_esp_surface_blend_alpha_pixel(
                    PixelOrder565<Panel>(row[x - area.x1]), source, a, plane.opacity));
        }
    }
}

}

bool Install(lv_display_t* display, DirectPresenter presenter, void* context) {
    if (display == nullptr || g_display != nullptr) return false;
    g_display = display;
    g_direct_presenter = presenter;
    g_direct_context = context;
    // Presenter blocks in PPA/DMA while Raster uses both CPUs for the next
    // frame. Only presentation and LVGL composition own the UI lock.
#if CONFIG_FREERTOS_TASK_CREATE_ALLOW_EXT_MEM
    constexpr auto stack_caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
#else
    constexpr auto stack_caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
#endif
    if (xTaskCreatePinnedToCoreWithCaps(Raster, "mosaico_raster", 4096, nullptr, 4,
                    &g_raster, 1, stack_caps) != pdPASS) {
        g_display = nullptr;
        return false;
    }
    if (xTaskCreatePinnedToCoreWithCaps(Presenter, "mosaico_pxa", 4096, nullptr, 5,
                    &g_presenter, 1, stack_caps) != pdPASS) {
        vTaskDeleteWithCaps(g_raster);
        g_raster = nullptr;
        g_display = nullptr;
        return false;
    }
    InitializeAcceleration();
    (void)pxa_esp_game_render_set_scale_profile(
        PXA_GAME_RENDER_SCALE_MASK_1X | PXA_GAME_RENDER_SCALE_MASK_2X |
            PXA_GAME_RENDER_SCALE_MASK_4X,
        PXA_GAME_RENDER_SCALE_1X);
    pxa_esp_surface_set_frame_ready_callback(FrameReady, nullptr);
    pxa_esp_surface_set_raster_ready_callback(RasterReady, nullptr);
    FrameReady(nullptr);
    return true;
}

static bool OpaqueOutsideSurface(const pxa_esp_surface_ui_alpha_plane_t& plane,
                                 const lv_area_t& surface) {
    // A letterboxed Surface can replace an ordinary LVGL refresh only when
    // its retained Canvas completely paints the matte. Check the actual alpha
    // bytes under this frame lease; transparent host content keeps its fallback.
    if (!plane.visible || plane.opacity != 255 || plane.x != 0 || plane.y != 0 ||
        plane.width != mosaico_board::kWidth || plane.height != mosaico_board::kHeight)
        return false;
    const auto opaque = [&](int y, int first, int end) {
        const uint8_t* alpha = plane.alpha + y * plane.alpha_stride_bytes + first;
        int count = end - first;
        while (count >= 4) {
            uint32_t word;
            std::memcpy(&word, alpha, sizeof(word));
            if (word != UINT32_MAX) return false;
            alpha += 4; count -= 4;
        }
        while (count-- > 0) if (*alpha++ != 255) return false;
        return true;
    };
    for (int y = 0; y < mosaico_board::kHeight; ++y) {
        if (y < surface.y1 || y > surface.y2) {
            if (!opaque(y, 0, mosaico_board::kWidth)) return false;
        } else if (!opaque(y, 0, surface.x1) ||
                   !opaque(y, surface.x2 + 1, mosaico_board::kWidth)) return false;
    }
    return true;
}

bool VisibleVideoArea(const pxa_esp_surface_frame_t& frame, lv_area_t* area) {
    return frame.pixels && frame.format == PXA_SURFACE_FORMAT_RGB565 &&
        frame.stride_bytes >= frame.width * sizeof(uint16_t) &&
        !frame.opaque_ui_region_count && !frame.system_alpha_plane.visible &&
        (!frame.ui_alpha_plane.visible || frame.suppress_guest_alpha) &&
        ResolveSurfaceArea(frame, area);
}

bool DirectFrameEligible(const pxa_esp_surface_frame_t& frame) {
    if (!frame.visible || frame.pixels == nullptr || frame.width == 0 ||
        frame.height == 0 || frame.format != PXA_SURFACE_FORMAT_RGB565 ||
        frame.opaque_ui_region_count != 0 ||
        frame.stride_bytes < frame.width * sizeof(uint16_t) ||
        frame.stride_bytes % sizeof(uint16_t) != 0)
        return false;
    // Visible planes must be complete. A missing trusted snapshot deliberately
    // falls back to LVGL rather than exposing the app above host controls.
    for (const auto* plane : {&frame.ui_alpha_plane, &frame.system_alpha_plane}) {
        if (plane == &frame.ui_alpha_plane && frame.suppress_guest_alpha) continue;
        if (plane->visible && (!plane->pixels || !plane->alpha ||
            !plane->width || !plane->height ||
            plane->pixel_stride_bytes < plane->width * sizeof(uint16_t) ||
            plane->pixel_stride_bytes % sizeof(uint16_t) != 0 ||
            plane->alpha_stride_bytes < plane->width)) return false;
    }
    const uint8_t scale = pxa_surface_fit_scale(
        frame.width, frame.height, mosaico_board::kWidth, mosaico_board::kHeight);
    if (!scale) return false;
    const int width = frame.width * scale, height = frame.height * scale;
    int x = frame.x, y = frame.y;
    if (x == 0 && y == 0 &&
        (width < mosaico_board::kWidth || height < mosaico_board::kHeight)) {
        x = (mosaico_board::kWidth - width) / 2;
        y = (mosaico_board::kHeight - height) / 2;
    }
    if (x < 0 || y < 0 || x > mosaico_board::kWidth - width ||
        y > mosaico_board::kHeight - height) return false;
    if (width == mosaico_board::kWidth && height == mosaico_board::kHeight) return true;
    const lv_area_t surface = {x, y, x + width - 1, y + height - 1};
    return (!frame.suppress_guest_alpha && OpaqueOutsideSurface(frame.ui_alpha_plane, surface)) ||
        OpaqueOutsideSurface(frame.system_alpha_plane, surface);
}

static bool CopyNativeAreaWithPpa(const lv_area_t& area, const uint8_t* source,
                                  uint32_t stride, uint8_t* pixels) {
    // SRM invalidates complete output rows, not just its block. Only use it
    // when those cache-line-aligned rows are completely overwritten; narrow
    // blocks could discard dirty CPU pixels outside the block.
    static_assert(mosaico_board::kWidth * sizeof(uint16_t) % 64 == 0);
    if (!g_ppa_srm || area.x1 != 0 || area.x2 != mosaico_board::kWidth - 1)
        return false;
    const ppa_srm_oper_config_t config = {
        .in = {.buffer = const_cast<uint8_t*>(source),
               .pic_w = stride / 2u, .pic_h = mosaico_board::kHeight,
               .block_w = static_cast<uint32_t>(lv_area_get_width(&area)),
               .block_h = static_cast<uint32_t>(lv_area_get_height(&area)),
               .block_offset_x = static_cast<uint32_t>(area.x1),
               .block_offset_y = static_cast<uint32_t>(area.y1),
               .srm_cm = PPA_SRM_COLOR_MODE_RGB565},
        .out = {.buffer = pixels,
                .buffer_size = static_cast<size_t>(mosaico_board::kWidth) * mosaico_board::kHeight * 2,
                .pic_w = mosaico_board::kWidth, .pic_h = mosaico_board::kHeight,
                .block_offset_x = static_cast<uint32_t>(area.x1),
                .block_offset_y = static_cast<uint32_t>(area.y1),
                .srm_cm = PPA_SRM_COLOR_MODE_RGB565},
        .rotation_angle = PPA_SRM_ROTATION_ANGLE_0,
        .scale_x = 1.0f, .scale_y = 1.0f,
        // CO5300 needs big-endian RGB565. PPA's input byte swap preserves
        // those bytes through the verified RGB565 -> RGB565 1x copy.
        .byte_swap = true,
        .mode = PPA_TRANS_MODE_BLOCKING,
    };
    if (ppa_do_scale_rotate_mirror(g_ppa_srm, &config) != ESP_OK) return false;
    return true;
}

bool CopyUiSnapshot(const lv_area_t& dirty, const uint8_t* pixels, uint8_t* snapshot) {
    if (!pixels || !snapshot || !mosaico_board::ValidDisplayArea(dirty)) return false;
    const auto area = mosaico_board::SnapshotArea(dirty);
    // One large operation amortizes cache synchronization and PPA setup.
    // Small/narrow changes keep the paired CPU conversion; no extra buffers/client.
    if (lv_area_get_size(&area) >= 4096 &&
        CopyNativeAreaWithPpa(area, pixels, mosaico_board::kWidth * 2, snapshot)) return true;
    return mosaico_board::CopyRefreshArea(area, pixels, snapshot, true);
}

bool TryAcceleratedDirectFrame(const pxa_esp_surface_frame_t& frame, uint8_t* pixels) {
    // The full-row SRM copy needs a complete native source. Letterboxed
    // surfaces use the CPU compositor and their opaque Canvas matte instead.
    if (!g_ppa_srm || !pixels || frame.x || frame.y ||
        frame.width != mosaico_board::kWidth || frame.height != mosaico_board::kHeight ||
        !DirectFrameEligible(frame)) return false;
    const uint8_t scale = pxa_surface_fit_scale(frame.width, frame.height,
        mosaico_board::kWidth, mosaico_board::kHeight);
    // SRM upscaling on S31 changes edge colors (82,468 differing pixels in
    // the 240x240 dungeon title). The panel byte swap must preserve exact
    // RGB565 pixels. Use CPU nearest-neighbor expansion for 2x/4x; retain
    // the verified byte-exact PPA copy at 1x without extra frame buffers.
    if (scale != 1) return false;
    const lv_area_t full = {0, 0, mosaico_board::kWidth - 1, mosaico_board::kHeight - 1};
    if (!CopyNativeAreaWithPpa(full, frame.pixels, frame.stride_bytes, pixels)) return false;
    if (!frame.suppress_guest_alpha)
        ComposePlaneArea(frame.ui_alpha_plane, full, pixels, mosaico_board::kWidth * 2);
    ComposePlaneArea(frame.system_alpha_plane, full, pixels, mosaico_board::kWidth * 2);
    return true;
}

uint32_t RasterTimeUs() { return g_raster_us.load(std::memory_order_relaxed); }

uint32_t AcceleratedFillCount() { return pxa_render_ppa_fill_count(); }

// Integer expansion and wire byte conversion share one sequential pass. The
// constant scale removes per-pixel division/modulo on S31; paired source reads
// also halve the loop overhead. memcpy preserves padded/unaligned row support.
template <int Scale, bool Panel>
static void ExpandRgb565Row(const uint8_t* source, uint16_t* output,
                           int32_t first, int32_t count) {
    static_assert(Scale == 2 || Scale == 4);
    if (first % Scale != 0) {
        uint16_t value;
        std::memcpy(&value, source + (first / Scale) * 2, 2);
        value = PixelOrder565<Panel>(value);
        const int32_t head = std::min<int32_t>(Scale - first % Scale, count);
        std::fill_n(output, head, value);
        first += head;
        output += head;
        count -= head;
    }
    source += (first / Scale) * 2;
    const int32_t whole = count / Scale;
    pxa_render_expand_rgb565(output, source, whole, Scale, Panel);
    source += whole * 2;
    output += whole * Scale;
    count -= whole * Scale;
    while (count > 0) {
        uint16_t value;
        std::memcpy(&value, source, 2);
        const int32_t tail = std::min<int32_t>(Scale, count);
        std::fill_n(output, tail, PixelOrder565<Panel>(value));
        source += 2;
        output += tail;
        count -= tail;
    }
}

// An expanded ARGB pixel can cover different background colors. Read the
// source once per run, but blend each partially transparent destination.
template <int Scale, bool Panel>
static void BlendArgbRow(const uint8_t* source, uint16_t* output,
                         int32_t first, int32_t count) {
    source += (first / Scale) * 4;
    int32_t offset = first % Scale;
    while (count > 0) {
        uint32_t argb;
        std::memcpy(&argb, source, sizeof(argb));
        const uint32_t alpha = argb >> 24;
        const int32_t repeat = std::min(Scale - offset, count);
        if (alpha != 0) {
            const uint16_t color = static_cast<uint16_t>(
                ((argb >> 8) & 0xf800u) | ((argb >> 5) & 0x07e0u) | ((argb >> 3) & 0x001fu));
            if (alpha == 255) {
                std::fill_n(output, repeat, PixelOrder565<Panel>(color));
            } else {
                const uint32_t inverse = 255u - alpha;
                for (int32_t i = 0; i < repeat; ++i) {
                    const uint16_t bg = PixelOrder565<Panel>(output[i]);
                    const uint32_t red = (color >> 11) + (((bg >> 11) * inverse + 128u) >> 8);
                    const uint32_t green = ((color >> 5) & 63u) +
                        ((((bg >> 5) & 63u) * inverse + 128u) >> 8);
                    const uint32_t blue = (color & 31u) + (((bg & 31u) * inverse + 128u) >> 8);
                    // Rounding can add up to one more than the channel holds.
                    output[i] = PixelOrder565<Panel>(
                        (std::min<uint32_t>(red, 31u) << 11) |
                        (std::min<uint32_t>(green, 63u) << 5) | std::min<uint32_t>(blue, 31u));
                }
            }
        }
        offset = 0;
        source += 4;
        output += repeat;
        count -= repeat;
    }
}

template <bool Panel>
uint64_t ComposeFrameImpl(const pxa_esp_surface_frame_t& frame,
                      const lv_area_t* area, uint8_t* pixels,
                      uint32_t stride_bytes) {
    if (area == nullptr || pixels == nullptr ||
        !mosaico_board::ValidDisplayArea(*area))
        return 0;
    const size_t area_width = lv_area_get_width(area);
    if (stride_bytes == 0) stride_bytes = area_width * sizeof(uint16_t);
    if (stride_bytes < area_width * sizeof(uint16_t) || stride_bytes % 2 != 0)
        return 0;
    const size_t bytes_per_pixel =
        frame.format == PXA_SURFACE_FORMAT_RGB565 ? 2 : 4;
    if (frame.pixels == nullptr || frame.width == 0 || frame.height == 0 ||
        (frame.format != PXA_SURFACE_FORMAT_RGB565 &&
         frame.format != PXA_SURFACE_FORMAT_ARGB8888_PREMULTIPLIED) ||
        frame.stride_bytes < frame.width * bytes_per_pixel)
        return 0;
    uint8_t scale = pxa_surface_fit_scale(
        frame.width, frame.height, mosaico_board::kWidth, mosaico_board::kHeight);
    if (scale == 0) scale = 1;
    int32_t origin_x = frame.x;
    int32_t origin_y = frame.y;
    const int32_t drawn_width = frame.width * scale;
    const int32_t drawn_height = frame.height * scale;
    if (origin_x == 0 && origin_y == 0 &&
        (drawn_width < mosaico_board::kWidth ||
         drawn_height < mosaico_board::kHeight)) {
        origin_x = (mosaico_board::kWidth - drawn_width) / 2;
        origin_y = (mosaico_board::kHeight - drawn_height) / 2;
    }
    // Positions beyond either edge have the same empty intersection. Bound
    // the geometry before adding scaled extents from a guest-supplied origin.
    origin_x = std::clamp<int32_t>(origin_x, -drawn_width, mosaico_board::kWidth);
    origin_y = std::clamp<int32_t>(origin_y, -drawn_height, mosaico_board::kHeight);
    const int32_t left = std::max<int32_t>(area->x1, origin_x);
    const int32_t right = std::min<int32_t>(area->x2 + 1, origin_x + drawn_width);
    const int32_t top = std::max<int32_t>(area->y1, origin_y);
    const int32_t bottom = std::min<int32_t>(area->y2 + 1, origin_y + drawn_height);
    const bool rgb565 = frame.format == PXA_SURFACE_FORMAT_RGB565;
    if (left < right && top < bottom) {
        // Sort the intersecting masks once. Each scanline then emits the gaps
        // between their union, even when masks overlap or arrive out of order.
        lv_area_t masks[PXA_SURFACE_MAX_OPAQUE_UI_REGIONS];
        unsigned mask_count = 0;
        for (unsigned i = 0; i < frame.opaque_ui_region_count &&
                             i < PXA_SURFACE_MAX_OPAQUE_UI_REGIONS; ++i) {
            const auto& r = frame.opaque_ui_regions[i];
            const int32_t x = origin_x + r.x * scale, y = origin_y + r.y * scale;
            const lv_area_t mask = {std::max(left, x), std::max(top, y),
                std::min(right, x + r.width * scale) - 1,
                std::min(bottom, y + r.height * scale) - 1};
            if (mask.x1 > mask.x2 || mask.y1 > mask.y2) continue;
            unsigned slot = mask_count++;
            while (slot && masks[slot - 1].x1 > mask.x1) {
                masks[slot] = masks[slot - 1];
                --slot;
            }
            masks[slot] = mask;
        }
        const bool packed = rgb565 && !mask_count && scale == 1 &&
            stride_bytes == size_t(right - left) * sizeof(uint16_t) &&
            frame.stride_bytes == stride_bytes;
        if (packed) {
            auto* destination = pixels + size_t(top - area->y1) * stride_bytes
                + size_t(left - area->x1) * sizeof(uint16_t);
            const auto* source = frame.pixels + size_t(top - origin_y) * frame.stride_bytes
                + size_t(left - origin_x) * sizeof(uint16_t);
            const size_t count = size_t(right - left) * (bottom - top);
            if constexpr (Panel)
                pxa_render_swap_rgb565(destination, source, count);
            else
                std::memcpy(destination, source, count * sizeof(uint16_t));
        }
        for (int32_t y = top; !packed && y < bottom; ++y) {
            const int32_t relative_y = y - origin_y;
            const uint8_t* source = frame.pixels + (relative_y / scale) * frame.stride_bytes;
            auto* row = reinterpret_cast<uint16_t*>(pixels + (y - area->y1) * stride_bytes);
            const bool repeated = rgb565 && y > top && relative_y % scale != 0;
            const auto draw = [&](int32_t x, int32_t end) {
                auto* out = row + (x - area->x1);
                const int32_t first = x - origin_x, count = end - x;
                if (repeated) {
                    std::memcpy(out, reinterpret_cast<uint8_t*>(out) - stride_bytes, count * 2);
                } else if (rgb565) {
                    if (scale == 2) ExpandRgb565Row<2, Panel>(source, out, first, count);
                    else if (scale == 4) ExpandRgb565Row<4, Panel>(source, out, first, count);
                    else if constexpr (Panel) pxa_render_swap_rgb565(out, source + first * 2, count);
                    else std::memcpy(out, source + first * 2, count * 2);
                } else if (scale == 2) BlendArgbRow<2, Panel>(source, out, first, count);
                else if (scale == 4) BlendArgbRow<4, Panel>(source, out, first, count);
                else BlendArgbRow<1, Panel>(source, out, first, count);
            };
            int32_t cursor = left;
            for (unsigned i = 0; i < mask_count; ++i) {
                const auto& mask = masks[i];
                if (y < mask.y1 || y > mask.y2) continue;
                if (cursor < mask.x1) draw(cursor, mask.x1);
                cursor = std::max(cursor, mask.x2 + 1);
            }
            if (cursor < right) draw(cursor, right);
        }
    }
    // A plane can extend outside the game or cover an opaque UI region.
    // Clip each immutable plane independently against the entire flush area.
    if (!frame.suppress_guest_alpha)
        ComposePlaneArea<Panel>(frame.ui_alpha_plane, *area, pixels, stride_bytes);
    ComposePlaneArea<Panel>(frame.system_alpha_plane, *area, pixels, stride_bytes);
    return frame.input_timestamp_us;
}

uint64_t ComposeFrame(const pxa_esp_surface_frame_t& frame, const lv_area_t* area,
                      uint8_t* pixels, uint32_t stride_bytes, PixelOrder order) {
    return order == PixelOrder::Panel
        ? ComposeFrameImpl<true>(frame, area, pixels, stride_bytes)
        : ComposeFrameImpl<false>(frame, area, pixels, stride_bytes);
}

uint64_t ComposeFlushArea(const lv_area_t* area, uint8_t* pixels,
                          uint32_t stride_bytes, PixelOrder order) {
    if (area == nullptr || pixels == nullptr ||
        !mosaico_board::ValidDisplayArea(*area)) return 0;
    const size_t row_bytes = lv_area_get_width(area) * sizeof(uint16_t);
    if (stride_bytes != 0 && (stride_bytes < row_bytes || stride_bytes % 2 != 0))
        return 0;
    pxa_esp_surface_frame_t frame;
    if (!pxa_esp_surface_acquire_prepared(&frame, false)) return 0;
    const uint64_t timestamp = ComposeFrame(frame, area, pixels, stride_bytes, order);
    pxa_esp_surface_release_frame(frame.lease);
    if (pxa_esp_surface_has_pending_raster_draw()) FrameReady(nullptr);
    return timestamp;
}

}

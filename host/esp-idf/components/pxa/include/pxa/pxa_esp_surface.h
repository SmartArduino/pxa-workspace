#ifndef PXA_ESP_SURFACE_H
#define PXA_ESP_SURFACE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "pxa/game_render.h"
#include "pxa/surface.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef void (*pxa_esp_surface_frame_ready_fn)(void *context);

/* The trusted UI renderer owns these buffers. Color is RGB565 and alpha is
 * A8; alpha is applied after the Guest Surface in the panel tile worker. */
typedef struct {
    const uint16_t *pixels;
    const uint8_t *alpha;
    uint32_t pixel_stride_bytes;
    uint32_t alpha_stride_bytes;
    int32_t x;
    int32_t y;
    uint16_t width;
    uint16_t height;
    uint8_t opacity;
    uint8_t visible;
    uint64_t revision;
} pxa_esp_surface_ui_alpha_plane_t;

static inline uint16_t pxa_esp_surface_blend_alpha_pixel(
    uint16_t destination, uint16_t foreground, uint8_t alpha,
    uint8_t opacity) {
    if (alpha == 0 || opacity == 0) return destination;
    if (opacity != 255) {
        alpha = (uint8_t)(((uint16_t)alpha * opacity + 127u) / 255u);
        if (alpha == 0) return destination;
    }
    if (alpha == 255) return foreground;
    const uint16_t inverse = (uint16_t)(255u - alpha);
    const uint16_t red = (uint16_t)((((foreground >> 11) * alpha +
                                    (destination >> 11) * inverse + 128u) >> 8));
    const uint16_t green = (uint16_t)((((((foreground >> 5) & 0x3fu) * alpha +
                                      ((destination >> 5) & 0x3fu) * inverse +
                                      128u) >> 8)));
    const uint16_t blue = (uint16_t)((((foreground & 0x1fu) * alpha +
                                     (destination & 0x1fu) * inverse +
                                     128u) >> 8));
    return (uint16_t)((red << 11) | (green << 5) | blue);
}

/* Source-over for one PXA_SURFACE_FORMAT_ARGB8888_PREMULTIPLIED pixel. The
 * source is truncated to RGB565 and the retained destination is rounded, so
 * their sum can be one more than a channel holds: it must not carry into the
 * next one. The clamp also covers colors that exceed their own alpha. */
static inline uint16_t pxa_esp_surface_blend_premultiplied_pixel(
    uint16_t destination, uint32_t argb) {
    const uint32_t alpha = argb >> 24;
    const uint32_t foreground = ((argb >> 8) & 0xf800u) |
        ((argb >> 5) & 0x07e0u) | ((argb >> 3) & 0x001fu);
    if (alpha == 0) return destination;
    if (alpha == 255) return (uint16_t)foreground;
    const uint32_t inverse = 255u - alpha;
    const uint32_t red = (foreground >> 11) +
        (((destination >> 11) * inverse + 128u) >> 8);
    const uint32_t green = ((foreground >> 5) & 0x3fu) +
        ((((destination >> 5) & 0x3fu) * inverse + 128u) >> 8);
    const uint32_t blue = (foreground & 0x1fu) +
        (((destination & 0x1fu) * inverse + 128u) >> 8);
    return (uint16_t)(((red < 31u ? red : 31u) << 11) |
                      ((green < 63u ? green : 63u) << 5) |
                      (blue < 31u ? blue : 31u));
}

/* A provider is called after a Surface frame lease is acquired. Its plane must
 * remain immutable until pxa_esp_surface_release_frame() for that lease. */
typedef bool (*pxa_esp_surface_ui_alpha_provider_fn)(
    void *context, pxa_esp_surface_ui_alpha_plane_t *plane);

/* Optional board accelerator for a full-frame stack of horizontal RGB565
 * bands. The callback completes synchronously before CPU rasterization. */
typedef bool (*pxa_esp_surface_fill_bands_fn)(
    void *context, uint16_t *pixels, uint32_t stride_pixels,
    uint16_t width, uint16_t height, const uint16_t *tops,
    const uint16_t *bottoms, const uint16_t *colors, uint8_t count);

/* RGB565 destination in physical row order. Rotation is measured in
 * clockwise quarter turns from the logical Surface. */
typedef struct {
    uint16_t *pixels;
    size_t size;
    uint32_t stride_bytes;
    uint16_t width, height;
    uint8_t rotation;
} pxa_esp_surface_native_target_t;

typedef bool (*pxa_esp_surface_native_draw_fn)(
    const void *payload, const pxa_esp_surface_native_target_t *dst);

/* The complete cache-aligned allocation for this active Host RGB writer.
 * Returns zero for a foreign buffer or mismatched logical extent. */
size_t pxa_esp_surface_staging_capacity(const uint8_t *pixels, size_t logical_bytes);

/* Only during a Host producer's synchronous fill callback. The slot owns
 * and reuses this 128-byte-aligned payload. Store all data needed to draw
 * after the producer closes. draw must support the logical RGB565 target
 * (rotation 0), including when its hardware accelerator is unavailable. */
bool pxa_esp_surface_stage_native(uint8_t *staging_rgb, size_t payload_bytes,
                                  pxa_esp_surface_native_draw_fn draw, void **payload);
/* Like stage_native, with an immutable external resource retained by the
 * slot. On success the caller transfers one reference to the Surface. The
 * release callback may run on either the producer or the display thread. */
typedef void (*pxa_esp_surface_native_release_fn)(const void *reference);
bool pxa_esp_surface_stage_native_reference(uint8_t *staging_rgb, size_t payload_bytes,
    pxa_esp_surface_native_draw_fn draw, const void *reference,
    pxa_esp_surface_native_release_fn release, void **payload);
void pxa_esp_surface_cancel_native(uint8_t *staging_rgb);

typedef struct {
    const uint8_t *pixels;
    uint32_t stride_bytes;
    uint16_t width;
    uint16_t height;
    uint16_t format;
    uint8_t flags;
    int32_t x;
    int32_t y;
    int16_t z;
    uint8_t visible;
    uint8_t opaque_ui_region_count;
    pxa_surface_damage_rect_t
        opaque_ui_regions[PXA_SURFACE_MAX_OPAQUE_UI_REGIONS];
    pxa_esp_surface_ui_alpha_plane_t ui_alpha_plane;
    pxa_esp_surface_ui_alpha_plane_t system_alpha_plane;
    uint8_t suppress_guest_alpha;
    /* Low 32 bits of raster completion, carried past lease release. This
     * occupies existing alignment padding before frame_id. */
    uint32_t raster_ready_tick_us;
    uint64_t frame_id;
    uint64_t input_timestamp_us;
    uint64_t lease;
    /* Available only to a native-aware presenter for the lifetime of lease. */
    const void *native_payload;
    pxa_esp_surface_native_draw_fn native_draw;
    /* Advisory changed rows [begin, end) of a newly queued byte-stream
     * frame. An empty interval gives the presenter no hint. */
    uint16_t damage_row_begin;
    uint16_t damage_row_end;
} pxa_esp_surface_frame_t;

/* Enforce padding reuse on the target ABI as well as the desktop ABI. */
typedef struct { char byte; uint64_t value; }
    pxa_esp_surface_frame_alignment_probe_t;
typedef char pxa_esp_surface_frame_timing_uses_padding[
    offsetof(pxa_esp_surface_frame_t, frame_id) ==
        ((offsetof(pxa_esp_surface_frame_t, suppress_guest_alpha) + 1 +
          offsetof(pxa_esp_surface_frame_alignment_probe_t, value) - 1) /
         offsetof(pxa_esp_surface_frame_alignment_probe_t, value) *
         offsetof(pxa_esp_surface_frame_alignment_probe_t, value)) ? 1 : -1];

typedef struct {
    uint16_t width;
    uint16_t height;
    int32_t x;
    int32_t y;
    uint16_t format;
    uint8_t visible;
    /* Advisory producer hint. Presenters must still check their acquired lease. */
    bool unobstructed;
    /* A game frame is queued, being rasterized, or ready for acquisition. */
    bool raster_pending;
    /* Host video surfaces share CPU and memory bandwidth with background IO. */
    bool host_produced;
} pxa_esp_surface_present_info_t;

typedef struct {
    uint64_t sample_to_guest_total_us;
    uint64_t sample_to_present_total_us;
    uint64_t sample_to_visible_total_us;
    uint32_t sample_to_guest_max_us;
    uint32_t sample_to_present_max_us;
    uint32_t sample_to_visible_max_us;
    uint32_t sample_to_guest_p95_us;
    uint32_t sample_to_present_p95_us;
    uint32_t sample_to_visible_p95_us;
    uint32_t sample_to_guest_count;
    uint32_t sample_to_present_count;
    uint32_t sample_to_visible_count;
} pxa_esp_surface_input_metrics_t;

/* Opt-in, bounded diagnostic samples. The probe allocates about 2.1 KiB of PSRAM
 * only between start and clear. A full buffer reports overflow instead of
 * silently overwriting earlier frames. Raster time excludes panel transfer;
 * present interval measures time between completed new GameRender frames.
 * Display mode instead counts all completed panel transfers, including LVGL
 * Canvas UI. Neither mode measures the panel's optical refresh rate. */
#define PXA_ESP_SURFACE_PERF_CAPACITY 256u
typedef enum {
    PXA_ESP_SURFACE_PERF_RASTER = 0,
    PXA_ESP_SURFACE_PERF_PRESENT_INTERVAL = 1,
} pxa_esp_surface_perf_kind_t;
typedef struct {
    uint32_t raster_count;
    uint32_t present_interval_count;
    uint32_t raster_overflow;
    uint32_t present_interval_overflow;
    uint32_t list_min_bytes;
    uint32_t list_max_bytes;
    uint32_t covered_min_pixels;
    uint32_t covered_max_pixels;
    uint32_t completed_frames;
    uint32_t window_us;
    uint8_t surface_changed;
    uint8_t display_mode;
    uint32_t max_interval_us;
    uint32_t first_delay_us;
    uint32_t tail_delay_us;
} pxa_esp_surface_perf_info_t;

/* ESP heap blocks owned directly by the Surface backend. These bytes are
 * outside the shared resource budget; counts use the allocator-reported block
 * size and include a replacement mailbox while the old one is still live. */
typedef struct {
    uint32_t frame_bytes;
    uint32_t scratch_bytes;
    uint32_t mailbox_bytes;
    uint32_t probe_bytes;
    uint32_t peak_total_bytes;
} pxa_esp_surface_memory_info_t;

void pxa_esp_surface_memory_snapshot(pxa_esp_surface_memory_info_t *info);

bool pxa_esp_surface_perf_start(void);
bool pxa_esp_surface_perf_start_display(void);
/* Call once after a successful LCD transfer, including UI-only frames. */
void pxa_esp_surface_note_display_frame_presented(uint64_t presented_us);
bool pxa_esp_surface_perf_stop(pxa_esp_surface_perf_info_t *info);
bool pxa_esp_surface_perf_read(pxa_esp_surface_perf_kind_t kind,
                               uint32_t offset, uint32_t *values,
                               uint32_t capacity, uint32_t *count);
void pxa_esp_surface_perf_clear(void);

void pxa_esp_surface_backend(pxa_surface_backend_t *backend);
void pxa_esp_game_render_backend(pxa_game_render_backend_t *backend);
pxa_status_t pxa_esp_game_render_execute_compute(void *context,
    const pxa_raster_compute_t *batch);
/* Board presenters register their supported integer scale set before an app
 * launches. The profile applies to subsequently initialized GameRender
 * services; the default is native 1x. */
bool pxa_esp_game_render_set_scale_profile(uint8_t supported_scale_mask,
                                           uint8_t default_scale);
void pxa_esp_game_render_get_scale_profile(
    pxa_game_render_target_profile_t *profile);
void pxa_esp_surface_set_frame_ready_callback(
    pxa_esp_surface_frame_ready_fn callback, void *context);
/* Optional route for boards with a separate queued-raster task. */
void pxa_esp_surface_set_raster_ready_callback(
    pxa_esp_surface_frame_ready_fn callback, void *context);
void pxa_esp_surface_set_release_ready_callback(
    pxa_esp_surface_frame_ready_fn callback, void *context);
void pxa_esp_surface_set_ui_alpha_provider(
    pxa_esp_surface_ui_alpha_provider_fn callback, void *context);
void pxa_esp_surface_set_system_alpha_provider(
    pxa_esp_surface_ui_alpha_provider_fn callback, void *context);
struct _lv_obj_t;
#define PXA_ESP_SYSTEM_OVERLAY_MAX_REFERENCE_OBJECTS 24u
/* Borrowed trusted LVGL roots; never include the application or launcher.
 * Call on the LVGL owner thread after layout/state changes and before deleting
 * a registered root. First publication enables the snapshot provider even in
 * product shells without the standalone UI. Hidden roots need no plane memory.
 * Up to PXA_ESP_SYSTEM_OVERLAY_MAX_REFERENCE_OBJECTS roots are supported. */
void pxa_esp_system_overlay_set_reference_objects(
    struct _lv_obj_t *const *objects, size_t count);
/* Suppress live Canvas painting under a full-width opaque shell overlay.
 * The shell invalidates rows it uncovers. Call under the LVGL lock. */
void pxa_esp_ui_set_canvas_covered_top(int32_t height);
void pxa_esp_surface_set_fill_bands_callback(
    pxa_esp_surface_fill_bands_fn callback, void *context);
/* Trusted LVGL content changed and must be composed above the Surface until
 * that Surface closes. Direct-mode applications must not use retained UI. */
void pxa_esp_surface_require_composition(void);
bool pxa_esp_surface_composition_required(void);
/* Temporarily compose a host-owned system overlay above the Surface. */
void pxa_esp_surface_set_system_overlay_visible(bool visible);
void pxa_esp_surface_set_power_overlay_visible(bool visible);
/* Runtime-owned modal prompts can overlap shell-managed overlays. Calls must
 * be balanced; direct scanout resumes only after the final leave and a fresh
 * complete Surface frame. */
void pxa_esp_surface_runtime_modal_enter(void);
void pxa_esp_surface_runtime_modal_leave(void);
void pxa_esp_surface_set_host_visible(bool visible);
/* Temporarily give output to an LVGL application snapshot/Recents, without
 * altering the running application's lifecycle or lock visibility gates. */
void pxa_esp_surface_set_presentation_visible(bool visible);
/* Suppress guest pixels while the system owns the full-screen debug installer. */
void pxa_esp_surface_set_debug_install_visible(bool visible);
void pxa_esp_surface_set_display_unlocked(bool unlocked);
/* A modal/visibility transition arms a barrier at the last submitted frame.
 * Direct scanout may resume only with a newer complete frame; LVGL composition
 * remains able to acquire the old frame while the barrier is armed. */
bool pxa_esp_surface_try_resume_direct_scanout(uint64_t frame_id);
void pxa_esp_surface_note_input_sample(uint64_t timestamp_us);
void pxa_esp_surface_note_input_delivered(uint64_t timestamp_us,
                                          uint64_t delivered_us);
/* Publish one accepted pointer sample for frame attribution and Guest latency. */
void pxa_esp_surface_note_pointer_delivered(uint64_t timestamp_us,
                                            uint64_t delivered_us);
/* Records the transfer-completion time of the first fully visible frame that
 * carries timestamp_us. */
void pxa_esp_surface_note_frame_presented(uint64_t timestamp_us,
                                          uint64_t presented_us);
/* Board presenter calls this once a GameRender frame reaches the panel. The
 * frame id deduplicates UI recompositions of the same Surface contents. */
void pxa_esp_surface_note_game_frame_presented(uint64_t frame_id,
                                                uint64_t presented_us);
/* Board-owned output metadata supplies raster-ready to actual panel-complete
 * latency after releasing the Surface lease. No additional frame queue. */
void pxa_esp_surface_note_raster_frame_presented(uint64_t frame_id,
                                                 uint64_t input_timestamp_us,
                                                 uint64_t presented_us,
                                                 uint32_t elapsed_us);
/* Report one completed content refresh, updating display or game PERF and
 * its input/raster timing together. Use frame_id zero for native UI. */
void pxa_esp_surface_note_panel_presented(uint64_t frame_id, uint64_t input_timestamp_us,
                                          uint32_t raster_ready_tick_us, uint64_t presented_us);
/* Match completion to the board's retained frame metadata, not to a Surface
 * lease which may already belong to the next frame. The low-word subtraction
 * is wrap-safe for the bounded display pipeline; no additional frame queue. */
static inline void pxa_esp_surface_note_display_latency(
    uint64_t frame_id, uint64_t input_timestamp_us,
    uint32_t raster_ready_tick_us, uint64_t completed_us) {
    if (raster_ready_tick_us != 0)
        pxa_esp_surface_note_raster_frame_presented(
            frame_id, input_timestamp_us, completed_us,
            (uint32_t)completed_us - raster_ready_tick_us);
    else
        pxa_esp_surface_note_frame_presented(input_timestamp_us, completed_us);
}
void pxa_esp_surface_take_input_metrics(
    pxa_esp_surface_input_metrics_t *metrics);
/* Presenter telemetry yields the counters to an active explicit PERF window.
 * Uses the existing optional probe; no additional queue, counters or setting. */
void pxa_esp_surface_take_display_input_metrics(
    pxa_esp_surface_input_metrics_t *metrics);
bool pxa_esp_surface_acquire_latest(pxa_esp_surface_frame_t *frame);
/* Read-only lease on the current frame, or on the first pending frame when
 * system UI covers the app. The preview does not consume a submission. */
bool pxa_esp_surface_acquire_current_for_preview(
    pxa_esp_surface_frame_t *frame);
/* Atomically acquires only a frame eligible to resume direct scanout. Unlike
 * the composition acquire path, this never consumes a modal-barrier frame. */
/* Same composition, fresh-frame and pending-raster checks as the direct
 * acquisition below. The presenter may draw the lease into its scan buffer. */
bool pxa_esp_surface_acquire_latest_native_for_direct(pxa_esp_surface_frame_t *frame);
/* Like acquire_latest, but leave a native picture unconverted. The caller
 * must respect all opaque/alpha regions and materialize for clipped draws. */
bool pxa_esp_surface_acquire_latest_for_composition(pxa_esp_surface_frame_t *frame);
bool pxa_esp_surface_acquire_latest_for_direct(
    pxa_esp_surface_frame_t *frame);
/* Raster-only work: no LVGL calls or alpha providers. May run outside the UI
 * lock; returns false if busy or no output buffer is currently available. */
bool pxa_esp_surface_prepare_latest_raster(void);
bool pxa_esp_surface_has_pending_raster_draw(void);
/* Acquire completed pixels without rasterizing. Like acquire_latest, callers
 * must hold the UI lock while consulting composition/alpha providers. */
bool pxa_esp_surface_acquire_prepared(pxa_esp_surface_frame_t *frame,
                                      bool direct_only);
/* For board presenters which blend both alpha planes themselves. Keeps the
 * direct-resume barrier and rejects opaque/modal fallback; caller must hold
 * the UI lock, validate placement/format and apply the returned planes. */
bool pxa_esp_surface_acquire_prepared_with_alpha(pxa_esp_surface_frame_t *frame);
/* The caller may draw a native payload directly to the panel. If it needs
 * logical RGB (e.g. to blend a HUD), materialize it under the same lease.
 * A native-only frame has pixels == NULL until materialization succeeds. */
bool pxa_esp_surface_acquire_prepared_native(pxa_esp_surface_frame_t *frame);
bool pxa_esp_surface_materialize_frame(pxa_esp_surface_frame_t *frame);
bool pxa_esp_surface_has_pending_frame(void);
/* True while an application Surface owns the panel, i.e. while the compositor
 * draws application frames instead of the LVGL shell. Host overlays only need
 * their composition planes built in that state. */
bool pxa_esp_surface_has_visible_surface(void);
/* Reads immutable placement data without acquiring a framebuffer lease. */
bool pxa_esp_surface_get_present_info(
    pxa_esp_surface_present_info_t *info);
/* End this reader lease. Mapped buffers remain the current composition
 * backdrop until a replacement reader lease begins; only the release event
 * authorizes the Guest to write them again. This requires no pixel copy. */
void pxa_esp_surface_release_frame(uint64_t lease);

#ifdef __cplusplus
}
#endif

#endif

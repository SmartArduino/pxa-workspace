#include "pxa/pxa_esp_surface.h"

#if defined(ESP_PLATFORM)

#include <string.h>

#ifdef PXA_SURFACE_COPY_PIXELS
extern void PXA_SURFACE_COPY_PIXELS(void *out, const void *in, size_t bytes);
#else
#define PXA_SURFACE_COPY_PIXELS memcpy
#endif

#include "esp_cache.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#if CONFIG_PXA_PARALLEL_RASTER
#include "esp_attr.h"
#include "freertos/semphr.h"
#endif
#if CONFIG_PXA_PARALLEL_RASTER || defined(PXA_HOST_SURFACE_ZERO_SLICE_BYTES)
#include "freertos/task.h"
#endif
#include "pxa/wire.h"
#include "pxa/raster_assets.h"
#include "pxa_esp_resource_memory.h"
#include "pxa_render_accel.h"
#include "sdkconfig.h"

#define PXA_ESP_SURFACE_MAX_BUFFERS 3
#define PXA_ESP_SURFACE_NONE (-1)
#define PXA_ESP_SURFACE_MAGIC UINT32_C(0x45504753)
#define PXA_ESP_SURFACE_LATENCY_BUCKETS 64u
/* P4 may use 128-byte L2 lines. Both the allocation and writeback range must
 * cover whole lines owned by this frame, including its final padded line. */
#if defined(CONFIG_CACHE_L2_CACHE_LINE_SIZE) && CONFIG_CACHE_L2_CACHE_LINE_SIZE > 64
#define PXA_ESP_SURFACE_CACHE_ALIGNMENT CONFIG_CACHE_L2_CACHE_LINE_SIZE
#else
#define PXA_ESP_SURFACE_CACHE_ALIGNMENT 64u
#endif
/* A video producer may use a PPA client with a 128-byte output constraint. */
#define PXA_HOST_FRAME_ALIGNMENT (PXA_ESP_SURFACE_CACHE_ALIGNMENT > 128u ? PXA_ESP_SURFACE_CACHE_ALIGNMENT : 128u)
static size_t host_frame_capacity(size_t bytes) {
    return (bytes + PXA_HOST_FRAME_ALIGNMENT - 1u) & ~(size_t)(PXA_HOST_FRAME_ALIGNMENT - 1u);
}

static void *alloc_raster_or_host_frame(uint32_t frame_bytes, bool host) {
    const size_t alignment = host ? PXA_HOST_FRAME_ALIGNMENT : PXA_ESP_SURFACE_CACHE_ALIGNMENT;
    const size_t bytes = ((size_t)frame_bytes + alignment - 1u) & ~(alignment - 1u);
    const uint32_t caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
#ifdef PXA_HOST_SURFACE_ZERO_SLICE_BYTES
    const size_t slice_bytes = PXA_HOST_SURFACE_ZERO_SLICE_BYTES;
    if (host && bytes >= 4 * slice_bytes) {
        uint8_t *frame = heap_caps_aligned_alloc(alignment, bytes, caps);
        if (!frame) return NULL;
        /* Limit sustained PSRAM writes while RGB DMA is scanning. Keep the
         * surface private until its entire buffer and padding are zeroed. */
        for (size_t offset = 0; offset < bytes; offset += slice_bytes) {
            const size_t remaining = bytes - offset;
            memset(frame + offset, 0, remaining < slice_bytes ? remaining : slice_bytes);
            if (remaining > slice_bytes) vTaskDelay(1);
        }
        return frame;
    }
#endif
    return heap_caps_aligned_calloc(alignment, 1, bytes, caps);
}
/* Three slots let the Guest queue one frame while the presenter renders the
 * previous one; a fourth submission replaces the pending list instead, which
 * keeps latency bounded without stalling the Guest. */
#define PXA_ESP_RASTER_MAILBOX_SLOTS 3u
#define PXA_ESP_RASTER_MAILBOX_MIN_BYTES UINT32_C(4096)
#define PXA_ESP_RASTER_MAILBOX_GROW_BYTES UINT32_C(4096)
#define PXA_ESP_SURFACE_FLAG_GAME_RENDER UINT8_C(8)
#define PXA_ESP_SURFACE_FLAG_RASTER_NO_SCRATCH UINT8_C(16)
#define PXA_ESP_SURFACE_FLAG_RASTER_COVERAGE UINT8_C(32)
#define PXA_ESP_SURFACE_FLAG_BORROW_COMMANDS UINT8_C(64)

static const char *const PXA_ESP_SURFACE_TAG = "PxaSurface";

#ifndef PXA_ESP_SURFACE_GUEST_MAPPING_SUPPORTED
#if defined(CONFIG_WAMR_LINEAR_MEMORY_RESERVE_MAX) && \
    CONFIG_WAMR_LINEAR_MEMORY_RESERVE_MAX
#define PXA_ESP_SURFACE_GUEST_MAPPING_SUPPORTED 1
#else
#define PXA_ESP_SURFACE_GUEST_MAPPING_SUPPORTED 0
#endif
#endif

/* A large lit palette can exceed the largest free internal block on a loaded
 * device; the raster reads the palette through the cache, so PSRAM stays a
 * working home. Textures already request the external class and keep no
 * fallback. */
typedef struct {
    const pxa_memory_allocator_t *primary;
    const pxa_memory_allocator_t *fallback;
} raster_allocator_t;

typedef struct {
    void *storage;
    size_t capacity;
    pxa_esp_surface_native_draw_fn draw;
    const void *reference;
    pxa_esp_surface_native_release_fn release;
    void *inline_payload;
    size_t inline_size;
    bool allow_inline;
    bool base_contains_packed;
    bool materialized;
} surface_native_slot_t;

typedef struct {
    uint32_t magic;
    const pxa_memory_allocator_t *resource_allocators[PXA_MEMORY_CLASSES];
    raster_allocator_t raster_allocators[PXA_MEMORY_CLASSES];
    uint8_t *buffers[PXA_ESP_SURFACE_MAX_BUFFERS];
    const pxa_memory_allocator_t *frame_allocator;
    surface_native_slot_t native[PXA_ESP_SURFACE_MAX_BUFFERS];
    uint8_t *readback;
    uint64_t readback_frame_id;
    uint8_t direct_uses;
    bool leased_readback;
    uint32_t frame_bytes;
    uint32_t stride_bytes;
    uint16_t width;
    uint16_t height;
    uint16_t format;
    uint8_t flags;
    uint8_t buffer_count;
    uint8_t closing;
    uint8_t writer_active;
    uint8_t acquire_active;
    uint8_t acquire_new;
    uint8_t mapped_registered;
    uint8_t release_head;
    uint8_t release_count;
    uint8_t release_pending_mask;
    int8_t writing;
    int8_t staged;
    int8_t pending;
    int8_t current;
    int8_t acquired;
    uint32_t acquire_generation;
    uint16_t pending_damage_row_begin;
    uint16_t pending_damage_row_end;
    uint64_t pending_frame_id;
    uint64_t current_frame_id;
    uint64_t acquired_frame_id;
    uint64_t pending_input_timestamp_us;
    uint64_t current_input_timestamp_us;
    uint64_t acquired_input_timestamp_us;
    uint64_t submitted_frames;
    uint64_t presented_frames;
    uint64_t dropped_frames;
    uint64_t replaced_frames;
    uint64_t released_frames;
    uint64_t last_frame_id;
    pxa_surface_release_t releases[PXA_ESP_SURFACE_MAX_BUFFERS];
    pxa_surface_layer_t layer;
    pxa_surface_damage_rect_t
        opaque_ui_regions[PXA_SURFACE_MAX_OPAQUE_UI_REGIONS];
    uint8_t opaque_ui_region_count;
    pxa_raster_bindings_t raster_bindings;
    pxa_raster_bindings_t raster_frame_bindings[PXA_ESP_RASTER_MAILBOX_SLOTS];
    uint16_t *raster_depth_buffer;
    uint8_t raster_scratch_mode;
    uint8_t *raster_draw_lists[PXA_ESP_RASTER_MAILBOX_SLOTS];
    uint32_t raster_draw_capacities[PXA_ESP_RASTER_MAILBOX_SLOTS];
    uint32_t raster_max_draw_bytes;
    pxa_raster_draw_list_view_t
        raster_draw_views[PXA_ESP_RASTER_MAILBOX_SLOTS];
    uint64_t raster_draw_frame_ids[PXA_ESP_RASTER_MAILBOX_SLOTS];
    uint64_t raster_draw_input_timestamps_us[PXA_ESP_RASTER_MAILBOX_SLOTS];
    uint64_t raster_draw_queued_us[PXA_ESP_RASTER_MAILBOX_SLOTS];
    uint64_t raster_buffer_ready_us[PXA_ESP_SURFACE_MAX_BUFFERS];
    int8_t raster_draw_pending;
    int8_t raster_draw_rendering;
    int8_t raster_draw_writing;
    // last_frame_id already stores the shared monotonic submit id. Reuse the
    // former duplicate raster submit id for actual presentation deduplication.
    uint64_t raster_presented_frame_id;
    pxa_raster_telemetry_t raster_telemetry;
    uint32_t raster_main_us;
    uint32_t raster_worker_us;
    uint16_t raster_split_row;
} pxa_esp_surface_t;

static portMUX_TYPE g_surface_lock = portMUX_INITIALIZER_UNLOCKED;
static pxa_esp_surface_t *g_surface;
static pxa_esp_surface_t *g_acquired_surface;
static uint32_t g_acquire_generation;
/* Shared raster worker/job must remain exclusive even across surface replacement. */
static bool g_materialize_active;
enum {
    PXA_SURFACE_NATIVE_FRAME = 0,
    PXA_SURFACE_NATIVE_SCRATCH,
    PXA_SURFACE_NATIVE_MAILBOX,
    PXA_SURFACE_NATIVE_PROBE,
    PXA_SURFACE_NATIVE_COUNT,
};
static portMUX_TYPE g_surface_memory_lock = portMUX_INITIALIZER_UNLOCKED;
static size_t g_surface_native_bytes[PXA_SURFACE_NATIVE_COUNT];
static size_t g_surface_native_total;
static size_t g_surface_native_peak_total;

static void surface_native_note_alloc(unsigned kind, void *memory) {
    size_t bytes;
    if (memory == NULL) return;
    bytes = heap_caps_get_allocated_size(memory);
    taskENTER_CRITICAL(&g_surface_memory_lock);
    g_surface_native_bytes[kind] += bytes;
    g_surface_native_total += bytes;
    if (g_surface_native_total > g_surface_native_peak_total)
        g_surface_native_peak_total = g_surface_native_total;
    taskEXIT_CRITICAL(&g_surface_memory_lock);
}

static void surface_native_release(unsigned kind, void *memory) {
    size_t bytes;
    if (memory == NULL) return;
    bytes = heap_caps_get_allocated_size(memory);
    taskENTER_CRITICAL(&g_surface_memory_lock);
    g_surface_native_bytes[kind] -= bytes;
    g_surface_native_total -= bytes;
    taskEXIT_CRITICAL(&g_surface_memory_lock);
    heap_caps_free(memory);
}

void pxa_esp_surface_memory_snapshot(pxa_esp_surface_memory_info_t *info) {
    if (info == NULL) return;
    taskENTER_CRITICAL(&g_surface_memory_lock);
    *info = (pxa_esp_surface_memory_info_t){
        .frame_bytes = (uint32_t)g_surface_native_bytes[PXA_SURFACE_NATIVE_FRAME],
        .scratch_bytes = (uint32_t)g_surface_native_bytes[PXA_SURFACE_NATIVE_SCRATCH],
        .mailbox_bytes = (uint32_t)g_surface_native_bytes[PXA_SURFACE_NATIVE_MAILBOX],
        .probe_bytes = (uint32_t)g_surface_native_bytes[PXA_SURFACE_NATIVE_PROBE],
        .peak_total_bytes = (uint32_t)g_surface_native_peak_total,
    };
    taskEXIT_CRITICAL(&g_surface_memory_lock);
}

typedef struct {
    uint32_t raster_us[PXA_ESP_SURFACE_PERF_CAPACITY];
    uint32_t present_interval_us[PXA_ESP_SURFACE_PERF_CAPACITY];
    pxa_esp_surface_t *surface;
    uint64_t last_present_us;
    uint64_t last_present_frame_id;
    uint64_t window_started_us;
    pxa_esp_surface_perf_info_t info;
    uint8_t active;
} pxa_esp_surface_perf_buffer_t;
static pxa_esp_surface_perf_buffer_t *g_perf;
static pxa_esp_surface_frame_ready_fn g_notify;
static void *g_notify_context;
static pxa_esp_surface_frame_ready_fn g_raster_notify;
static void *g_raster_notify_context;
static pxa_esp_surface_frame_ready_fn g_release_notify;
static void *g_release_notify_context;
static pxa_esp_surface_ui_alpha_provider_fn g_ui_alpha_provider;
static void *g_ui_alpha_provider_context;
static pxa_esp_surface_ui_alpha_provider_fn g_system_alpha_provider;
static void *g_system_alpha_provider_context;
static pxa_esp_surface_fill_bands_fn g_fill_bands;
static void *g_fill_bands_context;
static pxa_game_render_target_profile_t g_game_render_scale_profile = {
    0, 0, PXA_GAME_RENDER_SCALE_MASK_1X, PXA_GAME_RENDER_SCALE_1X};
static bool g_host_visible = true;
static bool g_display_unlocked = true;
static bool g_presentation_visible = true;
static bool g_debug_install_hidden = false;
static bool g_composition_required;
static bool g_system_overlay_visible;
static bool g_power_overlay_visible;
static uint32_t g_runtime_modal_count;
static bool g_direct_resume_barrier;
static uint64_t g_direct_resume_after_frame_id;
static uint64_t g_next_input_timestamp_us;
static pxa_esp_surface_input_metrics_t g_input_metrics;
static uint32_t latency_us(uint64_t started_us, uint64_t finished_us);
static bool materialize_latest_raster_draw(void);
static bool render_raster_draw(pxa_esp_surface_t *borrowed_surface,
    const uint8_t *borrowed_bytes, size_t borrowed_size, pxa_status_t *result,
    bool for_preview);

static bool perf_surface_matches_locked(pxa_esp_surface_t *surface) {
    if (g_perf == NULL || !g_perf->active || g_perf->info.display_mode ||
        surface == NULL) return false;
    if (g_perf->surface == NULL) g_perf->surface = surface;
    if (g_perf->surface == surface) return true;
    g_perf->info.surface_changed = 1;
    return false;
}

static bool perf_start(bool display_mode) {
    pxa_esp_surface_perf_buffer_t *fresh = heap_caps_calloc(
        1, sizeof(*fresh), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    pxa_esp_surface_perf_buffer_t *old;
    if (fresh == NULL) return false;
    surface_native_note_alloc(PXA_SURFACE_NATIVE_PROBE, fresh);
    fresh->active = 1;
    fresh->info.list_min_bytes = UINT32_MAX;
    fresh->info.covered_min_pixels = UINT32_MAX;
    fresh->info.display_mode = display_mode;
    taskENTER_CRITICAL(&g_surface_lock);
    fresh->window_started_us = (uint64_t)esp_timer_get_time();
    fresh->surface = g_surface;
    old = g_perf;
    g_perf = fresh;
    taskEXIT_CRITICAL(&g_surface_lock);
    surface_native_release(PXA_SURFACE_NATIVE_PROBE, old);
    return true;
}

bool pxa_esp_surface_perf_start(void) { return perf_start(false); }
bool pxa_esp_surface_perf_start_display(void) { return perf_start(true); }

bool pxa_esp_surface_perf_stop(pxa_esp_surface_perf_info_t *info) {
    if (info == NULL) return false;
    taskENTER_CRITICAL(&g_surface_lock);
    if (g_perf == NULL) {
        taskEXIT_CRITICAL(&g_surface_lock);
        return false;
    }
    if (g_perf->active) {
        const uint64_t stopped_us = (uint64_t)esp_timer_get_time();
        g_perf->active = 0;
        g_perf->info.window_us = latency_us(g_perf->window_started_us, stopped_us);
        g_perf->info.tail_delay_us = g_perf->last_present_us != 0
            ? latency_us(g_perf->last_present_us, stopped_us)
            : g_perf->info.window_us;
    }
    *info = g_perf->info;
    if (info->raster_count == 0) {
        info->list_min_bytes = 0;
        info->covered_min_pixels = 0;
    }
    taskEXIT_CRITICAL(&g_surface_lock);
    return true;
}

bool pxa_esp_surface_perf_read(pxa_esp_surface_perf_kind_t kind,
                               uint32_t offset, uint32_t *values,
                               uint32_t capacity, uint32_t *count) {
    const uint32_t *source;
    uint32_t remaining;
    if (values == NULL || count == NULL || capacity == 0 ||
        (kind != PXA_ESP_SURFACE_PERF_RASTER &&
         kind != PXA_ESP_SURFACE_PERF_PRESENT_INTERVAL))
        return false;
    taskENTER_CRITICAL(&g_surface_lock);
    if (g_perf == NULL || g_perf->active) {
        taskEXIT_CRITICAL(&g_surface_lock);
        return false;
    }
    source = kind == PXA_ESP_SURFACE_PERF_RASTER
                 ? g_perf->raster_us : g_perf->present_interval_us;
    remaining = kind == PXA_ESP_SURFACE_PERF_RASTER
                    ? g_perf->info.raster_count
                    : g_perf->info.present_interval_count;
    if (offset > remaining) {
        taskEXIT_CRITICAL(&g_surface_lock);
        return false;
    }
    remaining -= offset;
    if (remaining > capacity) remaining = capacity;
    memcpy(values, source + offset, remaining * sizeof(*values));
    *count = remaining;
    taskEXIT_CRITICAL(&g_surface_lock);
    return true;
}

void pxa_esp_surface_perf_clear(void) {
    pxa_esp_surface_perf_buffer_t *old;
    taskENTER_CRITICAL(&g_surface_lock);
    old = g_perf;
    g_perf = NULL;
    taskEXIT_CRITICAL(&g_surface_lock);
    surface_native_release(PXA_SURFACE_NATIVE_PROBE, old);
}

/* GameRender owns these scratch rows until both workers finish. */
#if CONFIG_IDF_TARGET_ESP32S31
#define execute_surface_raster_rows pxa_raster_execute_transient_depth_rows
#else
#define execute_surface_raster_rows pxa_raster_execute_draw_list_rows
#endif

#if CONFIG_PXA_PARALLEL_RASTER
#include "pxa_raster_handoff.h"
typedef struct {
    const uint8_t *bytes;
    const pxa_raster_draw_list_view_t *list;
    const pxa_raster_target_t *target;
    const pxa_raster_resources_t *resources;
    pxa_raster_telemetry_t telemetry;
    uint16_t row_begin;
    uint16_t row_end;
    uint32_t elapsed_us;
    const pxa_raster_compute_t *compute_batch;
    uint32_t byte_begin, byte_end;
} pxa_esp_raster_worker_job_t;

typedef struct {
    TaskHandle_t task;
    StaticTask_t task_storage;
    StaticSemaphore_t done_storage;
    SemaphoreHandle_t done;
    pxa_raster_handoff_t handoff;
    uint8_t attempted;
} pxa_esp_raster_worker_t;

/* Borrowed submissions run on the Guest thread; queued submissions run on
 * the presenter. Select the opposite core for each call. Notifications and
 * completion belong to each worker so a late wake cannot claim another
 * worker's next job. Job storage remains shared by the serialized renderer. */
static pxa_esp_raster_worker_t g_raster_workers[2];
EXT_RAM_BSS_ATTR static StackType_t
    g_raster_worker_stacks[2][CONFIG_PXA_RASTER_WORKER_STACK_SIZE];
static pxa_esp_raster_worker_job_t g_raster_worker_job;
static uint16_t g_raster_split_row;
static uint16_t g_raster_split_height;

static void execute_worker_job(void) {
    const uint64_t started_us = (uint64_t)esp_timer_get_time();
    if (g_raster_worker_job.compute_batch) {
        pxa_raster_compute_execute_range(g_raster_worker_job.compute_batch,
            g_raster_worker_job.byte_begin, g_raster_worker_job.byte_end);
    } else {
        memset(&g_raster_worker_job.telemetry, 0,
               sizeof(g_raster_worker_job.telemetry));
        execute_surface_raster_rows(
            g_raster_worker_job.bytes, g_raster_worker_job.list,
            g_raster_worker_job.target, g_raster_worker_job.resources,
            g_raster_worker_job.row_begin, g_raster_worker_job.row_end,
            &g_raster_worker_job.telemetry);
    }
    g_raster_worker_job.elapsed_us = latency_us(
        started_us, (uint64_t)esp_timer_get_time());
}

static void raster_worker_task(void *context) {
    pxa_esp_raster_worker_t *worker = context;
    for (;;) {
        (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        /* A late notification can outlive a job stolen by the owner. Only
         * a successful acquire permits accessing its borrowed inputs. */
        if (!pxa_raster_handoff_claim(&worker->handoff)) continue;
        execute_worker_job();
        xSemaphoreGive(worker->done);
    }
}

static void start_worker_job(pxa_esp_raster_worker_t *worker) {
    (void)xSemaphoreTake(worker->done, 0);
    pxa_raster_handoff_publish(&worker->handoff);
    xTaskNotifyGive(worker->task);
}

static int finish_worker_job(pxa_esp_raster_worker_t *worker) {
    /* The other core also runs LCD/audio tasks. If it has not started our
     * half, finish it here instead of sleeping behind unrelated work. */
    if (pxa_raster_handoff_claim(&worker->handoff)) {
        execute_worker_job();
        return 0;
    }
    (void)xSemaphoreTake(worker->done, portMAX_DELAY);
    return 1;
}

static pxa_esp_raster_worker_t *ensure_raster_worker(void) {
    unsigned core = CONFIG_PXA_RASTER_WORKER_AFFINITY;
    if (core == (unsigned)xPortGetCoreID()) core ^= 1u;
    pxa_esp_raster_worker_t *worker = &g_raster_workers[core];
    if (worker->task != NULL) return worker;
    if (worker->attempted) return NULL;
    worker->attempted = 1;
    worker->done = xSemaphoreCreateBinaryStatic(&worker->done_storage);
    if (worker->done != NULL) {
        worker->task = xTaskCreateStaticPinnedToCore(
            raster_worker_task, "pxa_raster",
            CONFIG_PXA_RASTER_WORKER_STACK_SIZE, worker,
            CONFIG_PXA_RASTER_WORKER_PRIORITY, g_raster_worker_stacks[core],
            &worker->task_storage, core);
    }
    if (worker->task == NULL) {
        ESP_LOGW(PXA_ESP_SURFACE_TAG,
                 "Parallel raster worker unavailable; using one core");
        return NULL;
    }
    ESP_LOGI(PXA_ESP_SURFACE_TAG,
             "Parallel raster worker: core=%d priority=%d stack=%uB PSRAM",
             (int)core,
             CONFIG_PXA_RASTER_WORKER_PRIORITY,
             (unsigned)CONFIG_PXA_RASTER_WORKER_STACK_SIZE);
    return worker;
}

static uint16_t current_raster_split(uint16_t height) {
    if (g_raster_split_height != height || g_raster_split_row == 0 ||
        g_raster_split_row >= height) {
        g_raster_split_height = height;
        g_raster_split_row = (uint16_t)(((uint32_t)height * 4u) / 5u);
        if (g_raster_split_row == 0) g_raster_split_row = 1;
        if (g_raster_split_row >= height) g_raster_split_row = height - 1u;
    }
    return g_raster_split_row;
}

static void update_raster_split(uint16_t height, uint16_t split,
                                uint32_t main_us, uint32_t worker_us) {
    uint16_t min_split = height / 4u;
    uint16_t max_split = (uint16_t)(((uint32_t)height * 7u) / 8u);
    uint16_t target;
    uint16_t max_step = height / 16u;
    uint64_t main_cost;
    uint64_t worker_cost;

    if (main_us == 0 || worker_us == 0 || split == 0 || split >= height) return;
    if (min_split == 0) min_split = 1;
    if (max_split >= height) max_split = height - 1u;
    if (max_step == 0) max_step = 1;

    /* Balance estimated per-row work without chasing single-frame spikes. */
    main_cost = ((uint64_t)main_us << 10u) / split;
    worker_cost = ((uint64_t)worker_us << 10u) / (height - split);
    /* Nearly empty rows of a very tall target can both round down to zero. */
    if (main_cost + worker_cost == 0) return;
    target = (uint16_t)(((uint64_t)height * worker_cost) /
                        (main_cost + worker_cost));
    if (target < min_split) target = min_split;
    if (target > max_split) target = max_split;
    if (target > split && target - split > max_step) {
        target = split + max_step;
    } else if (target < split && split - target > max_step) {
        target = split - max_step;
    }
    g_raster_split_row = target;
}
#endif

#define PXA_ESP_RASTER_BACKGROUND_BANDS 16u

static uint32_t prefill_raster_background(
    const uint8_t *bytes, const pxa_raster_draw_list_view_t *list,
    pxa_raster_target_t *target) {
    uint16_t tops[PXA_ESP_RASTER_BACKGROUND_BANDS];
    uint16_t bottoms[PXA_ESP_RASTER_BACKGROUND_BANDS];
    uint16_t colors[PXA_ESP_RASTER_BACKGROUND_BANDS];
    uint32_t offset = PXA_RASTER_DRAW_HEADER_BYTES;
    uint32_t cursor = 0;
    uint8_t count = 0;
    if (bytes == NULL || list == NULL ||
        target == NULL || target->pixels == NULL)
        return 0;
    pxa_esp_surface_fill_bands_fn fill = g_fill_bands ? g_fill_bands : pxa_render_fill_bands;
    /* CLEAR also resets depth/coverage in the CPU executor. Its normal
     * prefilled-command path preserves those semantics before skipping color. */
    if (list->command_count && bytes[offset] == PXA_RASTER_RECORD_CLEAR_RGB565 &&
        !(list->required_capabilities & PXA_RASTER_CAP_COVERAGE_MASK)) {
        tops[0] = 0; bottoms[0] = target->height;
        colors[0] = pxa_read_u16(bytes + offset + 4);
        return fill(g_fill_bands_context, target->pixels, target->stride_pixels,
                    target->width, target->height, tops, bottoms, colors, 1) ? 1 : 0;
    }
    while (count < PXA_ESP_RASTER_BACKGROUND_BANDS &&
           count < list->command_count) {
        const uint8_t *record = bytes + offset;
        const uint16_t size = pxa_read_u16(record + 2);
        int16_t x0;
        int16_t y0;
        int16_t x1;
        int16_t y1;
        int16_t x2;
        int16_t y2;
        int16_t x3;
        int16_t y3;
        uint32_t bottom;
        if (record[0] != PXA_RASTER_RECORD_FLAT_QUAD ||
            size != PXA_RASTER_FLAT_QUAD_BYTES)
            return 0;
        x0 = (int16_t)pxa_read_u16(record + 8);
        y0 = (int16_t)pxa_read_u16(record + 10);
        x1 = (int16_t)pxa_read_u16(record + 12);
        y1 = (int16_t)pxa_read_u16(record + 14);
        x2 = (int16_t)pxa_read_u16(record + 16);
        y2 = (int16_t)pxa_read_u16(record + 18);
        x3 = (int16_t)pxa_read_u16(record + 20);
        y3 = (int16_t)pxa_read_u16(record + 22);
        if (x0 != 0 || x3 != 0 ||
            x1 != (int32_t)target->width * 16 || x2 != x1 ||
            y0 != (int32_t)cursor * 16 || y1 != y0 || y2 != y3 ||
            y2 <= y0 || (y2 & 15) != 0)
            return 0;
        bottom = (uint32_t)y2 >> 4;
        if (bottom > target->height) return 0;
        tops[count] = (uint16_t)cursor;
        bottoms[count] = (uint16_t)bottom;
        colors[count] = pxa_read_u16(record + 4);
        cursor = bottom;
        ++count;
        offset += size;
        if (cursor == target->height) break;
    }
    if (cursor != target->height || count == 0) return 0;
    if (!fill(g_fill_bands_context, target->pixels,
                      target->stride_pixels, target->width, target->height,
                      tops, bottoms, colors, count))
        return 0;
    return count;
}
static uint32_t
    g_input_latency_histograms[3][PXA_ESP_SURFACE_LATENCY_BUCKETS];

enum {
    PXA_ESP_SURFACE_LATENCY_GUEST = 0,
    PXA_ESP_SURFACE_LATENCY_PRESENT,
    PXA_ESP_SURFACE_LATENCY_VISIBLE,
};

static uint32_t latency_us(uint64_t started_us, uint64_t finished_us) {
    const uint64_t elapsed = finished_us >= started_us
                                 ? finished_us - started_us
                                 : 0;
    return elapsed > UINT32_MAX ? UINT32_MAX : (uint32_t)elapsed;
}

static uint32_t latency_bucket(uint32_t elapsed_us) {
    if (elapsed_us < UINT32_C(32000)) return elapsed_us / 1000u;
    if (elapsed_us < UINT32_C(94000))
        return 32u + (elapsed_us - UINT32_C(32000)) / 2000u;
    return PXA_ESP_SURFACE_LATENCY_BUCKETS - 1u;
}

static uint32_t latency_bucket_upper_us(uint32_t bucket,
                                        uint32_t maximum_us) {
    if (maximum_us == 0) return 0;
    if (bucket < 32u) return (bucket + 1u) * 1000u;
    if (bucket < PXA_ESP_SURFACE_LATENCY_BUCKETS - 1u)
        return UINT32_C(32000) + (bucket - 31u) * 2000u;
    return maximum_us;
}

static void record_latency(uint8_t kind, uint32_t elapsed_us,
                           uint64_t *total_us, uint32_t *maximum_us,
                           uint32_t *count) {
    *total_us += elapsed_us;
    ++*count;
    if (elapsed_us > *maximum_us) *maximum_us = elapsed_us;
    ++g_input_latency_histograms[kind][latency_bucket(elapsed_us)];
}

static uint32_t latency_p95_us(uint8_t kind, uint32_t count,
                               uint32_t maximum_us) {
    const uint32_t target =
        (count / 100u) * 95u + ((count % 100u) * 95u + 99u) / 100u;
    uint32_t seen = 0;
    uint32_t bucket;
    if (count == 0) return 0;
    for (bucket = 0; bucket < PXA_ESP_SURFACE_LATENCY_BUCKETS; ++bucket) {
        seen += g_input_latency_histograms[kind][bucket];
        if (seen >= target)
            return latency_bucket_upper_us(bucket, maximum_us);
    }
    return maximum_us;
}

static void notify_frame_ready(void) {
    pxa_esp_surface_frame_ready_fn callback;
    void *context;
    taskENTER_CRITICAL(&g_surface_lock);
    if (g_raster_notify != NULL && g_surface != NULL && !g_surface->closing &&
        g_surface->raster_draw_pending != PXA_ESP_SURFACE_NONE) {
        callback = g_raster_notify;
        context = g_raster_notify_context;
    } else {
        callback = g_notify;
        context = g_notify_context;
    }
    if (!g_presentation_visible) callback = NULL;
    taskEXIT_CRITICAL(&g_surface_lock);
    if (callback != NULL) callback(context);
}

static void notify_release_ready(void) {
    pxa_esp_surface_frame_ready_fn callback;
    void *context;
    taskENTER_CRITICAL(&g_surface_lock);
    callback = g_release_notify;
    context = g_release_notify_context;
    taskEXIT_CRITICAL(&g_surface_lock);
    if (callback != NULL) callback(context);
}

static void release_native_reference(surface_native_slot_t *slot) {
    if (slot->reference) slot->release(slot->reference);
    slot->reference = NULL;
    slot->release = NULL;
}

static void destroy_surface(pxa_esp_surface_t *surface) {
    uint8_t index;
    if (surface == NULL) return;
    surface->magic = 0;
    for (index = 0; index < surface->buffer_count; ++index) {
        release_native_reference(&surface->native[index]);
        pxa_memory_release(surface->native[index].storage);
    }
    surface_native_release(PXA_SURFACE_NATIVE_FRAME, surface->readback);
    if ((surface->flags & PXA_SURFACE_FLAG_GUEST_MAPPED) == 0) {
        for (index = 0; index < surface->buffer_count; ++index)
            surface_native_release(PXA_SURFACE_NATIVE_FRAME,
                                   surface->buffers[index]);
    }
    pxa_raster_bindings_release(&surface->raster_bindings);
    for (index = 0; index < PXA_ESP_RASTER_MAILBOX_SLOTS; ++index) {
        pxa_raster_bindings_release(&surface->raster_frame_bindings[index]);
        surface_native_release(PXA_SURFACE_NATIVE_MAILBOX,
                               surface->raster_draw_lists[index]);
    }
    surface_native_release(PXA_SURFACE_NATIVE_SCRATCH,
                           surface->raster_depth_buffer);
    pxa_memory_release(surface);
}

static int buffer_is_free(const pxa_esp_surface_t *surface,
                          int index) {
    return index != surface->writing && index != surface->staged &&
           index != surface->pending && index != surface->current &&
           index != surface->acquired &&
           (surface->release_pending_mask & (1u << index)) == 0;
}

static int enqueue_release_locked(pxa_esp_surface_t *surface, int index,
                                  uint64_t frame_id) {
    uint8_t tail;
    if (index < 0 || index >= surface->buffer_count || frame_id == 0 ||
        surface->release_count >= surface->buffer_count ||
        (surface->release_pending_mask & (1u << index)) != 0)
        return 0;
    tail = (uint8_t)((surface->release_head + surface->release_count) %
                     surface->buffer_count);
    memset(&surface->releases[tail], 0, sizeof(surface->releases[tail]));
    surface->releases[tail].buffer_index = (uint8_t)index;
    surface->releases[tail].frame_id = frame_id;
    surface->release_pending_mask |= (uint8_t)(1u << index);
    ++surface->release_count;
    return 1;
}

static uint32_t free_buffer_count(
    const pxa_esp_surface_t *surface) {
    uint32_t count = 0;
    uint8_t index;
    for (index = 0; index < surface->buffer_count; ++index)
        if (buffer_is_free(surface, index)) ++count;
    return count;
}

static uint64_t latest_frame_id_locked(const pxa_esp_surface_t *surface) {
    uint64_t frame_id = surface->last_frame_id;
    if (surface->pending_frame_id > frame_id)
        frame_id = surface->pending_frame_id;
    if (surface->current_frame_id > frame_id)
        frame_id = surface->current_frame_id;
    if (surface->acquired_frame_id > frame_id)
        frame_id = surface->acquired_frame_id;
    return frame_id;
}

static pxa_status_t create_surface_with_raster_capacity(
    void *context, const pxa_surface_desc_t *desc,
    uint64_t *provider_surface, uint32_t *stride_bytes,
    uint32_t raster_draw_capacity) {
    pxa_esp_surface_t *surface;
    uint32_t frame_bytes;
    uint64_t frame_bytes64;
    uint8_t bytes_per_pixel;
    uint8_t index;
    (void)context;
    if (desc == NULL || provider_surface == NULL || stride_bytes == NULL ||
        desc->width == 0 ||
        desc->height == 0 || desc->buffer_count < 2 ||
        desc->buffer_count > PXA_ESP_SURFACE_MAX_BUFFERS)
        return PXA_STATUS_INVALID_ARGUMENT;
    if ((desc->flags & ~(PXA_SURFACE_FLAG_KNOWN_MASK |
                         PXA_ESP_SURFACE_FLAG_GAME_RENDER |
                         PXA_ESP_SURFACE_FLAG_RASTER_NO_SCRATCH |
                         PXA_ESP_SURFACE_FLAG_RASTER_COVERAGE |
                         PXA_ESP_SURFACE_FLAG_BORROW_COMMANDS)) != 0)
        return PXA_STATUS_UNSUPPORTED;
    if ((desc->flags & (PXA_ESP_SURFACE_FLAG_RASTER_NO_SCRATCH |
                        PXA_ESP_SURFACE_FLAG_RASTER_COVERAGE)) != 0 &&
        ((desc->flags & PXA_ESP_SURFACE_FLAG_GAME_RENDER) == 0 ||
         (desc->flags & (PXA_ESP_SURFACE_FLAG_RASTER_NO_SCRATCH |
                         PXA_ESP_SURFACE_FLAG_RASTER_COVERAGE)) ==
             (PXA_ESP_SURFACE_FLAG_RASTER_NO_SCRATCH |
              PXA_ESP_SURFACE_FLAG_RASTER_COVERAGE)))
        return PXA_STATUS_UNSUPPORTED;
    if ((desc->flags & PXA_SURFACE_FLAG_GUEST_MAPPED) != 0 &&
        (desc->flags & PXA_ESP_SURFACE_FLAG_GAME_RENDER) != 0)
        return PXA_STATUS_UNSUPPORTED;
    if (raster_draw_capacity != 0 &&
        ((desc->flags & PXA_ESP_SURFACE_FLAG_GAME_RENDER) == 0 ||
         raster_draw_capacity < PXA_RASTER_DRAW_HEADER_BYTES ||
         raster_draw_capacity > PXA_RASTER_MAX_DRAW_BYTES))
        return PXA_STATUS_UNSUPPORTED;
    if (desc->format == PXA_SURFACE_FORMAT_RGB565 &&
        (desc->flags & PXA_SURFACE_FLAG_PREMULTIPLIED_ALPHA) == 0)
        bytes_per_pixel = 2;
    else if (desc->format == PXA_SURFACE_FORMAT_ARGB8888_PREMULTIPLIED &&
             desc->flags == PXA_SURFACE_FLAG_PREMULTIPLIED_ALPHA)
        bytes_per_pixel = 4;
    else
        return PXA_STATUS_UNSUPPORTED;
    taskENTER_CRITICAL(&g_surface_lock);
    if (g_surface != NULL) {
        taskEXIT_CRITICAL(&g_surface_lock);
        return PXA_STATUS_RESOURCE_LIMIT;
    }
    taskEXIT_CRITICAL(&g_surface_lock);
    frame_bytes64 = (uint64_t)desc->width * desc->height * bytes_per_pixel;
    if (frame_bytes64 > UINT32_MAX ||
        frame_bytes64 > SIZE_MAX - (PXA_HOST_FRAME_ALIGNMENT - 1u))
        return PXA_STATUS_RESOURCE_LIMIT;
    frame_bytes = (uint32_t)frame_bytes64;
    surface = pxa_esp_resource_allocate(PXA_MEMORY_INTERNAL, PXA_MEMORY_METADATA, sizeof(*surface));
    if (surface == NULL) return PXA_STATUS_RESOURCE_LIMIT;
    memset(surface, 0, sizeof(*surface));
    /* The internal raster fallback points at the external allocator, so
     * resolve every class before wiring those pointers. */
    for (unsigned c = 0; c < PXA_MEMORY_CLASSES; ++c) {
        surface->resource_allocators[c] = pxa_esp_resource_allocator(c, PXA_MEMORY_RASTER);
    }
    for (unsigned c = 0; c < PXA_MEMORY_CLASSES; ++c) {
        surface->raster_allocators[c].primary = surface->resource_allocators[c];
        surface->raster_allocators[c].fallback =
            c == PXA_MEMORY_EXTERNAL
                ? NULL : surface->resource_allocators[PXA_MEMORY_EXTERNAL];
    }
    surface->buffer_count = desc->buffer_count;
    surface->flags = desc->flags;
    if (desc->flags & PXA_SURFACE_FLAG_HOST_PRODUCED)
        surface->frame_allocator = pxa_esp_resource_allocator(PXA_MEMORY_EXTERNAL, PXA_MEMORY_FRAME);
    surface->raster_max_draw_bytes = raster_draw_capacity != 0
                                         ? raster_draw_capacity
                                         : PXA_RASTER_MAX_DRAW_BYTES;
    surface->raster_scratch_mode =
        (desc->flags & PXA_ESP_SURFACE_FLAG_RASTER_NO_SCRATCH) != 0
            ? PXA_RASTER_SCRATCH_NONE
            : (desc->flags & PXA_ESP_SURFACE_FLAG_RASTER_COVERAGE) != 0
                  ? PXA_RASTER_SCRATCH_COVERAGE_2BIT
                  : PXA_RASTER_SCRATCH_DEPTH16;
    if ((desc->flags & PXA_SURFACE_FLAG_GUEST_MAPPED) != 0) {
        if (!PXA_ESP_SURFACE_GUEST_MAPPING_SUPPORTED) {
            ESP_LOGE(PXA_ESP_SURFACE_TAG,
                     "GuestMapped Surface requires "
                     "CONFIG_WAMR_LINEAR_MEMORY_RESERVE_MAX");
            destroy_surface(surface);
            return PXA_STATUS_UNSUPPORTED;
        }
    } else {
        for (index = 0; index < surface->buffer_count; ++index) {
            if ((desc->flags & (PXA_ESP_SURFACE_FLAG_GAME_RENDER | PXA_SURFACE_FLAG_HOST_PRODUCED)) != 0) {
                /* Cached PSRAM on purpose. The raster writes every pixel of this
                 * buffer and the DMA-mapped PSRAM pool is several times slower
                 * to write from the CPU (measured ~150 ns per pixel against
                 * ~20 ns for the same store loop in cached memory). Consumers
                 * read the frame either with the CPU (the pai-touch rotation) or
                 * through a DMA that the writer flushes with esp_cache_msync
                 * before handing the frame over. */
                const bool host = (desc->flags & PXA_SURFACE_FLAG_HOST_PRODUCED) != 0;
                surface->buffers[index] = alloc_raster_or_host_frame(frame_bytes, host);
            } else {
                surface->buffers[index] = heap_caps_calloc(
                    1, frame_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            }
            if (surface->buffers[index] == NULL) {
                destroy_surface(surface);
                return PXA_STATUS_RESOURCE_LIMIT;
            }
            surface_native_note_alloc(PXA_SURFACE_NATIVE_FRAME,
                                      surface->buffers[index]);
        }
        if ((desc->flags & PXA_ESP_SURFACE_FLAG_GAME_RENDER) != 0) {
            size_t scratch_bytes = 0;
            if (surface->raster_scratch_mode == PXA_RASTER_SCRATCH_DEPTH16)
                scratch_bytes = (size_t)desc->width * desc->height *
                                sizeof(*surface->raster_depth_buffer);
            else if (surface->raster_scratch_mode ==
                     PXA_RASTER_SCRATCH_COVERAGE_2BIT)
                scratch_bytes = (((size_t)desc->width + 7u) >> 3) *
                                desc->height * 2u;
            if (scratch_bytes != 0) {
                surface->raster_depth_buffer = heap_caps_aligned_alloc(
                    64, scratch_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
                if (surface->raster_depth_buffer == NULL) {
                    destroy_surface(surface);
                    return PXA_STATUS_RESOURCE_LIMIT;
                }
                surface_native_note_alloc(PXA_SURFACE_NATIVE_SCRATCH,
                                          surface->raster_depth_buffer);
            }
            for (index = 0; index < PXA_ESP_RASTER_MAILBOX_SLOTS &&
                 !(desc->flags & PXA_ESP_SURFACE_FLAG_BORROW_COMMANDS); ++index) {
                const uint32_t initial_capacity =
                    raster_draw_capacity != 0
                        ? raster_draw_capacity
                        : PXA_ESP_RASTER_MAILBOX_MIN_BYTES;
                surface->raster_draw_lists[index] = heap_caps_malloc(
                    initial_capacity,
                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
                if (surface->raster_draw_lists[index] == NULL) {
                    destroy_surface(surface);
                    return PXA_STATUS_RESOURCE_LIMIT;
                }
                surface_native_note_alloc(PXA_SURFACE_NATIVE_MAILBOX,
                                          surface->raster_draw_lists[index]);
                surface->raster_draw_capacities[index] =
                    initial_capacity;
            }
        }
    }
    surface->magic = PXA_ESP_SURFACE_MAGIC;
    surface->frame_bytes = frame_bytes;
    surface->stride_bytes = (uint32_t)desc->width * bytes_per_pixel;
    surface->width = desc->width;
    surface->height = desc->height;
    surface->format = desc->format;
    surface->writing = PXA_ESP_SURFACE_NONE;
    surface->staged = PXA_ESP_SURFACE_NONE;
    surface->pending = PXA_ESP_SURFACE_NONE;
    surface->current = PXA_ESP_SURFACE_NONE;
    surface->acquired = PXA_ESP_SURFACE_NONE;
    surface->raster_draw_pending = PXA_ESP_SURFACE_NONE;
    surface->raster_draw_rendering = PXA_ESP_SURFACE_NONE;
    surface->raster_draw_writing = PXA_ESP_SURFACE_NONE;
    surface->layer.width = desc->width;
    surface->layer.height = desc->height;
    taskENTER_CRITICAL(&g_surface_lock);
    if (g_surface != NULL) {
        taskEXIT_CRITICAL(&g_surface_lock);
        destroy_surface(surface);
        return PXA_STATUS_RESOURCE_LIMIT;
    }
    g_surface = surface;
    g_composition_required = false;
    g_direct_resume_barrier = false;
    g_direct_resume_after_frame_id = 0;
    taskEXIT_CRITICAL(&g_surface_lock);
    *provider_surface = (uint64_t)(uintptr_t)surface;
    *stride_bytes = surface->stride_bytes;
    ESP_LOGI(PXA_ESP_SURFACE_TAG,
             "Created: %ux%u format=%u buffers=%u flags=0x%02x mapped=%u",
             (unsigned)surface->width, (unsigned)surface->height,
             (unsigned)surface->format, (unsigned)surface->buffer_count,
             (unsigned)surface->flags,
             (unsigned)((surface->flags & PXA_SURFACE_FLAG_GUEST_MAPPED) != 0));
    return PXA_STATUS_OK;
}

static pxa_status_t create_surface(
    void *context, const pxa_surface_desc_t *desc,
    uint64_t *provider_surface, uint32_t *stride_bytes) {
    return create_surface_with_raster_capacity(
        context, desc, provider_surface, stride_bytes, 0);
}

static pxa_status_t register_surface_buffers(
    void *context, uint64_t provider_surface, uint8_t *pixels, size_t size) {
    pxa_esp_surface_t *surface =
        (pxa_esp_surface_t *)(uintptr_t)provider_surface;
    uintptr_t native_alignment_mask;
    uint8_t index;
    (void)context;
    if (surface == NULL || pixels == NULL) return PXA_STATUS_INVALID_ARGUMENT;
    taskENTER_CRITICAL(&g_surface_lock);
    if (surface->magic != PXA_ESP_SURFACE_MAGIC || surface->closing ||
        (surface->flags & PXA_SURFACE_FLAG_GUEST_MAPPED) == 0) {
        taskEXIT_CRITICAL(&g_surface_lock);
        return PXA_STATUS_BAD_STATE;
    }
    /* The Guest SDK enforces the 64-byte Wasm offset contract. Translation
     * adds the runtime's pinned linear-memory base, which is not required to
     * retain that alignment. These pixels are CPU-read into a separate DMA
     * output buffer, so the translated address only needs format alignment. */
    native_alignment_mask =
        surface->format == PXA_SURFACE_FORMAT_ARGB8888_PREMULTIPLIED ? 3u : 1u;
    if (((uintptr_t)pixels & native_alignment_mask) != 0) {
        taskEXIT_CRITICAL(&g_surface_lock);
        return PXA_STATUS_INVALID_ARGUMENT;
    }
    if (surface->mapped_registered) {
        taskEXIT_CRITICAL(&g_surface_lock);
        return PXA_STATUS_BAD_STATE;
    }
    if (size != (size_t)surface->frame_bytes * surface->buffer_count) {
        taskEXIT_CRITICAL(&g_surface_lock);
        return PXA_STATUS_INVALID_ARGUMENT;
    }
    for (index = 0; index < surface->buffer_count; ++index)
        surface->buffers[index] = pixels + (size_t)index * surface->frame_bytes;
    surface->mapped_registered = 1;
    taskEXIT_CRITICAL(&g_surface_lock);
    ESP_LOGI(PXA_ESP_SURFACE_TAG,
             "Guest buffers registered: frame_bytes=%u count=%u total=%u",
             (unsigned)surface->frame_bytes, (unsigned)surface->buffer_count,
             (unsigned)size);
    return PXA_STATUS_OK;
}

static pxa_status_t acquire_surface_buffer(
    void *context, uint64_t provider_surface, uint8_t *buffer_index) {
    pxa_esp_surface_t *surface =
        (pxa_esp_surface_t *)(uintptr_t)provider_surface;
    uint8_t index;
    (void)context;
    if (surface == NULL || buffer_index == NULL)
        return PXA_STATUS_INVALID_ARGUMENT;
    taskENTER_CRITICAL(&g_surface_lock);
    if (surface->magic != PXA_ESP_SURFACE_MAGIC || surface->closing ||
        !surface->mapped_registered) {
        taskEXIT_CRITICAL(&g_surface_lock);
        return PXA_STATUS_BAD_STATE;
    }
    if (surface->writing != PXA_ESP_SURFACE_NONE) {
        taskEXIT_CRITICAL(&g_surface_lock);
        return PXA_STATUS_BAD_STATE;
    }
    for (index = 0; index < surface->buffer_count; ++index) {
        if (buffer_is_free(surface, index)) {
            surface->writing = (int8_t)index;
            *buffer_index = index;
            taskEXIT_CRITICAL(&g_surface_lock);
            return PXA_STATUS_OK;
        }
    }
    taskEXIT_CRITICAL(&g_surface_lock);
    return PXA_STATUS_WOULD_BLOCK;
}

static pxa_status_t present_surface_buffer(
    void *context, uint64_t provider_surface, uint8_t buffer_index,
    uint64_t frame_id) {
    pxa_esp_surface_t *surface =
        (pxa_esp_surface_t *)(uintptr_t)provider_surface;
    (void)context;
    if (surface == NULL || frame_id == 0)
        return PXA_STATUS_INVALID_ARGUMENT;
    const uint64_t present_call_us = (uint64_t)esp_timer_get_time();
    uint64_t input_timestamp_us;
    int release_ready = 0;
    int first_frame = 0;
    taskENTER_CRITICAL(&g_surface_lock);
    if (surface->magic != PXA_ESP_SURFACE_MAGIC || surface->closing ||
        !surface->mapped_registered) {
        taskEXIT_CRITICAL(&g_surface_lock);
        return PXA_STATUS_BAD_STATE;
    }
    if (buffer_index >= surface->buffer_count ||
        surface->writing != (int8_t)buffer_index ||
        frame_id <= surface->last_frame_id) {
        taskEXIT_CRITICAL(&g_surface_lock);
        return PXA_STATUS_BAD_STATE;
    }
    if (surface->pending != PXA_ESP_SURFACE_NONE &&
        (surface->pending == surface->acquired ||
         !enqueue_release_locked(surface, surface->pending,
                                 surface->pending_frame_id))) {
        taskEXIT_CRITICAL(&g_surface_lock);
        return PXA_STATUS_WOULD_BLOCK;
    }
    if (surface->pending != PXA_ESP_SURFACE_NONE) {
        release_ready = 1;
        ++surface->dropped_frames;
        ++surface->replaced_frames;
    }
    input_timestamp_us = g_next_input_timestamp_us != 0
                             ? g_next_input_timestamp_us
                             : surface->pending_input_timestamp_us;
    if (g_next_input_timestamp_us != 0) {
        const uint32_t elapsed = latency_us(g_next_input_timestamp_us,
                                            present_call_us);
        record_latency(PXA_ESP_SURFACE_LATENCY_PRESENT, elapsed,
                       &g_input_metrics.sample_to_present_total_us,
                       &g_input_metrics.sample_to_present_max_us,
                       &g_input_metrics.sample_to_present_count);
    }
    surface->pending = (int8_t)buffer_index;
    surface->pending_frame_id = frame_id;
    surface->pending_input_timestamp_us = input_timestamp_us;
    g_next_input_timestamp_us = 0;
    surface->last_frame_id = frame_id;
    surface->writing = PXA_ESP_SURFACE_NONE;
    first_frame = surface->submitted_frames == 0;
    ++surface->submitted_frames;
    taskEXIT_CRITICAL(&g_surface_lock);
    if (first_frame) {
        ESP_LOGI(PXA_ESP_SURFACE_TAG,
                 "First frame submitted: id=%llu buffer=%u",
                 (unsigned long long)frame_id, (unsigned)buffer_index);
    }
    if (release_ready) notify_release_ready();
    notify_frame_ready();
    return PXA_STATUS_OK;
}

static pxa_status_t peek_surface_release(
    void *context, uint64_t provider_surface, pxa_surface_release_t *release) {
    pxa_esp_surface_t *surface =
        (pxa_esp_surface_t *)(uintptr_t)provider_surface;
    (void)context;
    if (surface == NULL || release == NULL) return PXA_STATUS_INVALID_ARGUMENT;
    taskENTER_CRITICAL(&g_surface_lock);
    if (surface->magic != PXA_ESP_SURFACE_MAGIC || surface->closing) {
        taskEXIT_CRITICAL(&g_surface_lock);
        return PXA_STATUS_BAD_STATE;
    }
    if (surface->release_count == 0) {
        taskEXIT_CRITICAL(&g_surface_lock);
        return PXA_STATUS_WOULD_BLOCK;
    }
    *release = surface->releases[surface->release_head];
    taskEXIT_CRITICAL(&g_surface_lock);
    return PXA_STATUS_OK;
}

static void consume_surface_release(void *context, uint64_t provider_surface) {
    pxa_esp_surface_t *surface =
        (pxa_esp_surface_t *)(uintptr_t)provider_surface;
    pxa_surface_release_t *release;
    (void)context;
    if (surface == NULL) return;
    taskENTER_CRITICAL(&g_surface_lock);
    if (surface->magic != PXA_ESP_SURFACE_MAGIC || surface->closing ||
        surface->release_count == 0) {
        taskEXIT_CRITICAL(&g_surface_lock);
        return;
    }
    release = &surface->releases[surface->release_head];
    surface->release_pending_mask &=
        (uint8_t)~(uint8_t)(1u << release->buffer_index);
    memset(release, 0, sizeof(*release));
    surface->release_head =
        (uint8_t)((surface->release_head + 1u) % surface->buffer_count);
    --surface->release_count;
    ++surface->released_frames;
    taskEXIT_CRITICAL(&g_surface_lock);
}

/* The synchronous fill owns this slot until it returns. Close defers
 * destruction to that writer, including while an allocation is in progress. */
static surface_native_slot_t *native_writer(uint8_t *pixels,
                                           const pxa_memory_allocator_t **allocator, size_t *capacity) {
    surface_native_slot_t *slot = NULL;
    taskENTER_CRITICAL(&g_surface_lock);
    pxa_esp_surface_t *surface = g_surface;
    if (surface && surface->writer_active && surface->writing >= 0 &&
        surface->frame_allocator && pixels == surface->buffers[surface->writing]) {
        slot = &surface->native[surface->writing];
        if (allocator) *allocator = surface->frame_allocator;
        if (capacity) *capacity = host_frame_capacity(surface->frame_bytes);
    }
    taskEXIT_CRITICAL(&g_surface_lock);
    return slot;
}

static void *native_payload(const surface_native_slot_t *slot) {
    if (slot->inline_payload) return slot->inline_payload;
    return (void *)(((uintptr_t)slot->storage + 127u) & ~(uintptr_t)127u);
}

size_t pxa_esp_surface_staging_capacity(const uint8_t *pixels, size_t bytes) {
    size_t capacity = 0;
    taskENTER_CRITICAL(&g_surface_lock);
    const pxa_esp_surface_t *surface = g_surface;
    if (surface && surface->writer_active && surface->writing >= 0 &&
        (surface->flags & PXA_SURFACE_FLAG_HOST_PRODUCED) &&
        pixels == surface->buffers[surface->writing] && bytes == surface->frame_bytes)
        capacity = host_frame_capacity(bytes);
    taskEXIT_CRITICAL(&g_surface_lock);
    return capacity;
}

static bool stage_native(uint8_t *staging_rgb, size_t bytes,
    pxa_esp_surface_native_draw_fn draw, const void *reference,
    pxa_esp_surface_native_release_fn release, void **payload) {
    if (!payload) return false;
    *payload = NULL;
    if (!bytes || bytes > SIZE_MAX - 254u || !draw) return false;
    const pxa_memory_allocator_t *allocator;
    size_t inline_capacity;
    surface_native_slot_t *slot = native_writer(staging_rgb, &allocator, &inline_capacity);
    if (!slot || slot->draw) return false;
    if (!reference && slot->allow_inline && bytes <= inline_capacity) {
        slot->inline_payload = staging_rgb;
        slot->inline_size = bytes;
        slot->base_contains_packed = true;
        slot->draw = draw;
        slot->materialized = false;
        *payload = staging_rgb;
        return true;
    }
    if (bytes > slot->capacity) {
        pxa_memory_release(slot->storage);
        const size_t rounded = (bytes + 127u) & ~(size_t)127u;
        slot->storage = pxa_memory_allocate(allocator, rounded + 127u);
        slot->capacity = slot->storage ? rounded : 0;
        if (!slot->storage) return false;
    }
    slot->draw = draw;
    slot->reference = reference;
    slot->release = release;
    slot->materialized = false;
    *payload = native_payload(slot);
    return true;
}

bool pxa_esp_surface_stage_native(uint8_t *staging_rgb, size_t bytes,
                                  pxa_esp_surface_native_draw_fn draw, void **payload) {
    return stage_native(staging_rgb, bytes, draw, NULL, NULL, payload);
}

bool pxa_esp_surface_stage_native_reference(uint8_t *staging_rgb, size_t bytes,
    pxa_esp_surface_native_draw_fn draw, const void *reference,
    pxa_esp_surface_native_release_fn release, void **payload) {
    if (!reference || !release) return false;
    return stage_native(staging_rgb, bytes, draw, reference, release, payload);
}

void pxa_esp_surface_cancel_native(uint8_t *staging_rgb) {
    surface_native_slot_t *slot = native_writer(staging_rgb, NULL, NULL);
    if (slot) {
        release_native_reference(slot);
        slot->draw = NULL;
        slot->inline_payload = NULL;
    }
}

static bool draw_slot(pxa_esp_surface_t *surface, int index, const void *packed, uint8_t *rgb) {
    const pxa_esp_surface_native_target_t target = {
        .pixels = (uint16_t *)rgb, .size = host_frame_capacity(surface->frame_bytes),
        .stride_bytes = surface->stride_bytes, .width = surface->width,
        .height = surface->height, .rotation = 0
    };
    return surface->native[index].draw(packed, &target);
}

/* The reader is exclusive across the entire Surface. Host-produced frame
 * IDs increase strictly, including after mailbox replacement. The preview
 * and a resumed composition of that ID can reuse this one logical frame. */
static bool materialize_read_lease(pxa_esp_surface_t *surface, int index) {
    surface_native_slot_t *slot = &surface->native[index];
    if (!slot->draw) return true;
    if (!slot->inline_payload) {
        if (!slot->materialized)
            slot->materialized = draw_slot(surface, index, native_payload(slot), surface->buffers[index]);
        return slot->materialized;
    }
    if (surface->readback_frame_id != surface->acquired_frame_id) {
        if (!surface->readback) {
            surface->readback = heap_caps_aligned_calloc(PXA_HOST_FRAME_ALIGNMENT, 1,
                host_frame_capacity(surface->frame_bytes), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (!surface->readback) return false;
            surface_native_note_alloc(PXA_SURFACE_NATIVE_FRAME, surface->readback);
        }
        surface->readback_frame_id = 0;
        if (!draw_slot(surface, index, slot->inline_payload, surface->readback)) return false;
        surface->readback_frame_id = surface->acquired_frame_id;
    }
    surface->leased_readback = true;
    return true;
}

/* Another lease may be drawing into the shared readback at the same time.
 * The free slot's packed bytes alone have to survive this rare transition.
 * A failed native renderer may partially write its target: restore the
 * original payload before the caller retries. */
static pxa_status_t restore_partial_writer(pxa_esp_surface_t *surface, int index) {
    surface_native_slot_t *slot = &surface->native[index];
    uint8_t *base = surface->buffers[index];
    if (slot->inline_payload) {
        const size_t capacity = (slot->inline_size + 127u) & ~(size_t)127u;
        void *storage = pxa_memory_allocate(surface->frame_allocator, capacity + 127u);
        if (!storage) return PXA_STATUS_RESOURCE_LIMIT;
        uint8_t *copy = (uint8_t *)(((uintptr_t)storage + 127u) & ~(uintptr_t)127u);
        memcpy(copy, base, slot->inline_size);
        const bool ok = draw_slot(surface, index, copy, base);
        if (!ok) memcpy(base, copy, slot->inline_size);
        pxa_memory_release(storage);
        if (!ok) return PXA_STATUS_IO_ERROR;
    } else if (!slot->materialized && !draw_slot(surface, index, native_payload(slot), base)) {
        return PXA_STATUS_IO_ERROR;
    }
    (void)esp_cache_msync(base, host_frame_capacity(surface->frame_bytes), ESP_CACHE_MSYNC_FLAG_DIR_C2M);
    slot->base_contains_packed = false;
    return PXA_STATUS_OK;
}

static void clear_region_exterior(pxa_esp_surface_t *surface, uint8_t *base,
                                  const pxa_surface_damage_rect_t *r) {
    const size_t stride = surface->stride_bytes;
    const size_t left = (size_t)r->x * 2;
    const size_t right = ((size_t)r->x + r->width) * 2;
    if (r->y == 0 && r->height == surface->height && !left && right == stride) return;
    memset(base, 0, r->y * stride);
    if (left || right != stride) {
        for (unsigned y = r->y; y < (unsigned)r->y + r->height; ++y) {
            uint8_t *row = base + y * stride;
            memset(row, 0, left);
            memset(row + right, 0, stride - right);
        }
    }
    const size_t end = ((size_t)r->y + r->height) * stride;
    memset(base + end, 0, surface->frame_bytes - end);
    (void)esp_cache_msync(base, host_frame_capacity(surface->frame_bytes), ESP_CACHE_MSYNC_FLAG_DIR_C2M);
}

static pxa_status_t fill_host_slot(pxa_esp_surface_t *surface, int index,
                                   pxa_surface_fill_fn fill, void *source) {
    surface_native_slot_t *slot = &surface->native[index];
    uint8_t *base = surface->buffers[index];
    const pxa_surface_region_fill_t *region = NULL;
    if (fill == pxa_surface_fill_region) {
        region = source;
        if (!region || !region->fill || !region->region.width || !region->region.height ||
            (uint32_t)region->region.x + region->region.width > surface->width ||
            (uint32_t)region->region.y + region->region.height > surface->height)
            return PXA_STATUS_INVALID_ARGUMENT;
    } else if (slot->base_contains_packed || (slot->reference && !slot->materialized)) {
        /* An ordinary fill can read or update only part of the old RGB. */
        const pxa_status_t status = restore_partial_writer(surface, index);
        if (status) return status;
    }

    release_native_reference(slot);
    slot->draw = NULL;
    slot->inline_payload = NULL;
    slot->allow_inline = region != NULL;
    fill(source, base, surface->stride_bytes, (uint8_t)index);
    slot->allow_inline = false;
    if (region && region->status && *region->status) {
        /* A failed fused operation may not have written any RGB pixels. */
        if (slot->base_contains_packed) {
            memset(base, 0, surface->frame_bytes);
            (void)esp_cache_msync(base, host_frame_capacity(surface->frame_bytes),
                                  ESP_CACHE_MSYNC_FLAG_DIR_C2M);
        }
        slot->base_contains_packed = false;
        release_native_reference(slot);
        slot->draw = NULL;
        slot->inline_payload = NULL;
    } else if (!slot->draw) {
        if (region && slot->base_contains_packed)
            clear_region_exterior(surface, base, &region->region);
        slot->base_contains_packed = false;
        slot->inline_payload = NULL;
    }
    if (slot->storage && slot->inline_payload) {
        pxa_memory_release(slot->storage);
        slot->storage = NULL;
        slot->capacity = 0;
    }
    return PXA_STATUS_OK;
}

static pxa_status_t stage_pixels(uint64_t provider_surface, const uint8_t *pixels,
                                 size_t size, pxa_surface_fill_fn fill, void *source) {
    pxa_esp_surface_t *surface =
        (pxa_esp_surface_t *)(uintptr_t)provider_surface;
    int index = PXA_ESP_SURFACE_NONE;
    uint8_t cursor;
    int destroy = 0;
    if (surface == NULL) return PXA_STATUS_INVALID_ARGUMENT;
    taskENTER_CRITICAL(&g_surface_lock);
    if (surface->magic != PXA_ESP_SURFACE_MAGIC ||
        surface->closing || (pixels && size != surface->frame_bytes) ||
        (!pixels != !!(surface->flags & PXA_SURFACE_FLAG_HOST_PRODUCED)) ||
        (surface->flags & (PXA_SURFACE_FLAG_GUEST_MAPPED |
                           PXA_ESP_SURFACE_FLAG_GAME_RENDER)) != 0) {
        taskEXIT_CRITICAL(&g_surface_lock);
        return PXA_STATUS_BAD_STATE;
    }
    if (!pixels && !fill) {
        surface->staged = PXA_ESP_SURFACE_NONE;
        taskEXIT_CRITICAL(&g_surface_lock);
        return PXA_STATUS_OK;
    }
    if (surface->staged != PXA_ESP_SURFACE_NONE ||
        surface->writer_active) {
        taskEXIT_CRITICAL(&g_surface_lock);
        return PXA_STATUS_WOULD_BLOCK;
    }
    for (cursor = 0; cursor < surface->buffer_count; ++cursor) {
        if (buffer_is_free(surface, cursor)) {
            index = cursor;
            break;
        }
    }
    if (index == PXA_ESP_SURFACE_NONE) {
        taskEXIT_CRITICAL(&g_surface_lock);
        return PXA_STATUS_WOULD_BLOCK;
    }
    surface->writing = (int8_t)index;
    surface->writer_active = 1;
    taskEXIT_CRITICAL(&g_surface_lock);

    pxa_status_t result = PXA_STATUS_OK;
    if (fill)
        result = fill_host_slot(surface, index, fill, source);
    else
        PXA_SURFACE_COPY_PIXELS(surface->buffers[index], pixels, size);

    taskENTER_CRITICAL(&g_surface_lock);
    surface->writer_active = 0;
    surface->writing = PXA_ESP_SURFACE_NONE;
    const bool closing = surface->closing;
    if (!closing && !result)
        surface->staged = (int8_t)index;
    else if (closing && !surface->acquire_active)
        destroy = 1;
    taskEXIT_CRITICAL(&g_surface_lock);
    if (destroy) destroy_surface(surface);
    return closing ? PXA_STATUS_BAD_STATE : result;
}

static pxa_status_t write_surface(void *context, uint64_t provider_surface,
                                  const uint8_t *pixels, size_t size) {
    (void)context;
    if (!pixels) return PXA_STATUS_INVALID_ARGUMENT;
    return stage_pixels(provider_surface, pixels, size, NULL, NULL);
}

static pxa_status_t stage_producer_surface(void *context, uint64_t provider_surface,
                                           pxa_surface_fill_fn fill, void *source) {
    (void)context;
    return stage_pixels(provider_surface, NULL, 0, fill, source);
}

static pxa_status_t queue_frame(
    void *context, uint64_t provider_surface, uint64_t frame_id,
    const pxa_surface_damage_rect_t *damage, uint8_t damage_count, bool ordered) {
    pxa_esp_surface_t *surface =
        (pxa_esp_surface_t *)(uintptr_t)provider_surface;
    (void)context;
    if (surface == NULL || frame_id == 0) return PXA_STATUS_INVALID_ARGUMENT;
    uint16_t first = UINT16_MAX;
    uint32_t end = 0;
    if (damage && damage_count <= PXA_SURFACE_MAX_DAMAGE_RECTS) {
        for (uint8_t i = 0; i < damage_count; ++i) {
            const uint32_t bottom = (uint32_t)damage[i].y + damage[i].height;
            if (damage[i].y < first) first = damage[i].y;
            if (bottom > end) end = bottom;
        }
    }
    taskENTER_CRITICAL(&g_surface_lock);
    if (surface->magic != PXA_ESP_SURFACE_MAGIC || surface->closing ||
        (surface->flags & (PXA_SURFACE_FLAG_GUEST_MAPPED |
                           PXA_ESP_SURFACE_FLAG_GAME_RENDER)) != 0) {
        taskEXIT_CRITICAL(&g_surface_lock);
        return PXA_STATUS_BAD_STATE;
    }
    if (surface->staged == PXA_ESP_SURFACE_NONE ||
        ((surface->flags & PXA_SURFACE_FLAG_HOST_PRODUCED) && frame_id <= surface->last_frame_id)) {
        taskEXIT_CRITICAL(&g_surface_lock);
        return PXA_STATUS_BAD_STATE;
    }
    if (surface->pending != PXA_ESP_SURFACE_NONE) {
        if (ordered) {
            taskEXIT_CRITICAL(&g_surface_lock);
            return PXA_STATUS_WOULD_BLOCK;
        }
        if (!surface->pending_damage_row_end || !end) {
            end = 0;
        } else {
            if (surface->pending_damage_row_begin < first) first = surface->pending_damage_row_begin;
            if (surface->pending_damage_row_end > end) end = surface->pending_damage_row_end;
        }
        ++surface->dropped_frames;
    }
    surface->last_frame_id = frame_id;
    surface->pending = surface->staged;
    surface->staged = PXA_ESP_SURFACE_NONE;
    if (end > surface->height) end = 0;
    surface->pending_damage_row_begin = end ? first : 0;
    surface->pending_damage_row_end = (uint16_t)end;
    surface->pending_frame_id = frame_id;
    ++surface->submitted_frames;
    taskEXIT_CRITICAL(&g_surface_lock);
    notify_frame_ready();
    return PXA_STATUS_OK;
}

static pxa_status_t queue_surface(
    void *context, uint64_t provider_surface, uint64_t frame_id,
    const pxa_surface_damage_rect_t *damage, uint8_t damage_count) {
    return queue_frame(context, provider_surface, frame_id, damage, damage_count, false);
}

static pxa_status_t queue_surface_ordered(
    void *context, uint64_t provider_surface, uint64_t frame_id,
    const pxa_surface_damage_rect_t *damage, uint8_t damage_count) {
    return queue_frame(context, provider_surface, frame_id, damage, damage_count, true);
}

static uint32_t raster_capabilities(void) {
    return PXA_RASTER_CAP_FLAT_QUAD | PXA_RASTER_CAP_TEXTURED_QUAD |
           PXA_RASTER_CAP_ADDITIVE_SPRITE | PXA_RASTER_CAP_SPRITE_BATCH |
           PXA_RASTER_CAP_TRIANGLE_BATCH | PXA_RASTER_CAP_AFFINE_UV |
           PXA_RASTER_CAP_TEXTURE_SLOTS_48 |
           PXA_RASTER_CAP_PAINTER_POLYGON |
           PXA_RASTER_CAP_LIT_PALETTE_DEPTH |
           PXA_RASTER_CAP_DEPTH_CUTOUT |
           PXA_RASTER_CAP_FIXED_ALPHA_BLEND |
           PXA_RASTER_CAP_COVERAGE_MASK |
           PXA_RASTER_CAP_SPRITE_PALETTE_RAMP |
           PXA_RASTER_CAP_SPRITE_TEXEL_ALPHA |
           PXA_RASTER_CAP_PAINTER_PERSPECTIVE |
           PXA_RASTER_CAP_PAINTER_DEPTH | PXA_RASTER_CAP_REGION_UPLOAD;
}

static void *allocate_raster_resource(void *context, size_t size) {
    const raster_allocator_t *allocator = (const raster_allocator_t *)context;
#if CONFIG_PXA_RASTER_INTERNAL_ALLOCATION_MAX_BYTES > 0
    if (allocator->fallback != NULL &&
        size > CONFIG_PXA_RASTER_INTERNAL_ALLOCATION_MAX_BYTES)
        return pxa_memory_allocate(allocator->fallback, size);
#endif
    void *memory = pxa_memory_allocate(allocator->primary, size);
    if (memory == NULL && allocator->fallback != NULL) {
        memory = pxa_memory_allocate(allocator->fallback, size);
        if (memory != NULL)
            ESP_LOGI(PXA_ESP_SURFACE_TAG,
                     "raster upload of %u bytes used PSRAM after internal failed",
                     (unsigned)size);
    }
    return memory;
}

static void free_raster_resource(void *context, void *memory) {
    (void)context;
    pxa_memory_release(memory);
}

static pxa_status_t raster_upload_surface(void *context,
                                          uint64_t provider_surface,
                                          const uint8_t *bytes, size_t size) {
    pxa_esp_surface_t *surface =
        (pxa_esp_surface_t *)(uintptr_t)provider_surface;
    pxa_raster_asset_t *replacement = NULL;
    pxa_raster_asset_t *previous = NULL;
    pxa_raster_asset_t *base;
    pxa_raster_upload_view_t upload;
    pxa_status_t status;
    int destroy;
    (void)context;
    if (surface == NULL || bytes == NULL) return PXA_STATUS_INVALID_ARGUMENT;
    status = pxa_raster_decode_upload(bytes, size, &upload);
    if (status != PXA_STATUS_OK) return status;
    taskENTER_CRITICAL(&g_surface_lock);
    if (surface->magic != PXA_ESP_SURFACE_MAGIC || surface->closing ||
        (surface->flags & PXA_ESP_SURFACE_FLAG_GAME_RENDER) == 0) {
        taskEXIT_CRITICAL(&g_surface_lock);
        return PXA_STATUS_BAD_STATE;
    }
    if (pxa_raster_bindings_try_patch_exclusive_locked(&surface->raster_bindings, &upload)) {
        taskEXIT_CRITICAL(&g_surface_lock);
        return PXA_STATUS_OK;
    }
    ++surface->writer_active;
    base = pxa_raster_upload_base(&surface->raster_bindings, &upload);
    pxa_raster_asset_retain(base);
    taskEXIT_CRITICAL(&g_surface_lock);

    unsigned cls = (upload.kind == PXA_RASTER_UPLOAD_TEXTURE_INDEX8 ||
                    upload.kind == PXA_RASTER_UPLOAD_TEXTURE_REGION)
        ? PXA_MEMORY_EXTERNAL : PXA_MEMORY_INTERNAL;
    status = pxa_raster_asset_from_upload_with_base(bytes, size, base,
        allocate_raster_resource, free_raster_resource,
        (void *)&surface->raster_allocators[cls], &replacement);
    taskENTER_CRITICAL(&g_surface_lock);
    if (surface->closing) status = PXA_STATUS_CANCELLED;
    else if (status == PXA_STATUS_OK &&
             base != pxa_raster_upload_base(&surface->raster_bindings, &upload))
        status = PXA_STATUS_WOULD_BLOCK;
    if (status == PXA_STATUS_OK)
        previous = pxa_raster_bindings_replace(&surface->raster_bindings,
                                                upload.slot, replacement);
    --surface->writer_active;
    destroy = surface->closing && !surface->writer_active &&
              !surface->acquire_active;
    taskEXIT_CRITICAL(&g_surface_lock);
    pxa_raster_asset_release(base);
    pxa_raster_asset_release(previous);
    pxa_raster_asset_release(replacement);
    if (destroy) destroy_surface(surface);
    return status;
}

static pxa_status_t raster_bind_assets(void *context, uint64_t provider_surface,
    const pxa_raster_bindings_t *replacement, uint64_t texture_mask, uint8_t update_palette) {
    pxa_esp_surface_t *surface = (pxa_esp_surface_t *)(uintptr_t)provider_surface;
    pxa_raster_bindings_t retired = {0};
    (void)context;
    if (!surface || !replacement) return PXA_STATUS_INVALID_ARGUMENT;
    taskENTER_CRITICAL(&g_surface_lock);
    if (surface->magic != PXA_ESP_SURFACE_MAGIC || surface->closing ||
        !(surface->flags & PXA_ESP_SURFACE_FLAG_GAME_RENDER)) {
        taskEXIT_CRITICAL(&g_surface_lock);
        return PXA_STATUS_BAD_STATE;
    }
    pxa_raster_bindings_update(&surface->raster_bindings, replacement, texture_mask, update_palette, &retired);
    taskEXIT_CRITICAL(&g_surface_lock);
    pxa_raster_bindings_release(&retired);
    return PXA_STATUS_OK;
}

static pxa_status_t raster_submit_surface(void *context,
                                          uint64_t provider_surface,
                                          const uint8_t *bytes, size_t size) {
    pxa_esp_surface_t *surface =
        (pxa_esp_surface_t *)(uintptr_t)provider_surface;
    pxa_raster_resources_t resources;
    pxa_raster_bindings_t bindings = {0};
    pxa_raster_bindings_t dropped_bindings;
    pxa_raster_target_t target;
    pxa_raster_draw_list_view_t list;
    pxa_raster_rejection_t rejection = {0};
    pxa_status_t status;
    uint8_t *mailbox;
    uint8_t *replacement = NULL;
    uint8_t *previous = NULL;
    uint32_t capacity;
    uint32_t replacement_capacity = 0;
    uint64_t submit_us;
    uint64_t input_timestamp_us;
    int replaced_pending;
    int mailbox_index;
    int submit_busy;
    int destroy = 0;
    (void)context;
    if (surface == NULL || bytes == NULL) return PXA_STATUS_INVALID_ARGUMENT;
    if (size < PXA_RASTER_DRAW_HEADER_BYTES ||
        size > PXA_RASTER_MAX_DRAW_BYTES)
        return PXA_STATUS_LIMIT_EXCEEDED;
    submit_us = (uint64_t)esp_timer_get_time();
    taskENTER_CRITICAL(&g_surface_lock);
    if (surface->magic != PXA_ESP_SURFACE_MAGIC || surface->closing ||
        (surface->flags & PXA_ESP_SURFACE_FLAG_GAME_RENDER) == 0 ||
        surface->raster_draw_writing != PXA_ESP_SURFACE_NONE) {
        submit_busy = surface->raster_draw_writing != PXA_ESP_SURFACE_NONE;
        taskEXIT_CRITICAL(&g_surface_lock);
        return submit_busy ? PXA_STATUS_WOULD_BLOCK : PXA_STATUS_BAD_STATE;
    }
    if (size > surface->raster_max_draw_bytes) {
        taskEXIT_CRITICAL(&g_surface_lock);
        return PXA_STATUS_LIMIT_EXCEEDED;
    }

    if (surface->flags & PXA_ESP_SURFACE_FLAG_BORROW_COMMANDS) {
        /* Keep the context alive across the renderer's separate lock scope. */
        ++surface->writer_active;
        taskEXIT_CRITICAL(&g_surface_lock);
        status = PXA_STATUS_WOULD_BLOCK;
        (void)render_raster_draw(surface, bytes, size, &status, false);
        taskENTER_CRITICAL(&g_surface_lock);
        --surface->writer_active;
        if (surface->closing) status = PXA_STATUS_CANCELLED;
        destroy = surface->closing && !surface->writer_active && !surface->acquire_active;
        taskEXIT_CRITICAL(&g_surface_lock);
        if (destroy) destroy_surface(surface);
        return status;
    }

    target.pixels = (uint16_t *)surface->buffers[0];
    target.depth_pixels = surface->raster_depth_buffer;
    target.scratch_mode = surface->raster_scratch_mode;
    target.stride_pixels = surface->stride_bytes / sizeof(uint16_t);
    target.depth_stride_pixels = surface->width;
    target.width = surface->width;
    target.height = surface->height;
    target.prefilled_commands = 0;
    replaced_pending = surface->raster_draw_pending;
    mailbox_index = PXA_ESP_SURFACE_NONE;
    {
        /* Prefer a slot that is neither being rendered nor holding the pending
         * list so the Guest can queue ahead of the rasterizer. */
        int candidate;
        for (candidate = 0; candidate < (int)PXA_ESP_RASTER_MAILBOX_SLOTS;
             ++candidate) {
            if (candidate != surface->raster_draw_rendering &&
                candidate != replaced_pending) {
                mailbox_index = candidate;
                break;
            }
        }
    }
    /* At most one list is rendering and one is pending. The third slot must
     * remain available so validation never modifies an accepted list. */
    if (mailbox_index == PXA_ESP_SURFACE_NONE) {
        taskEXIT_CRITICAL(&g_surface_lock);
        return PXA_STATUS_WOULD_BLOCK;
    }
    input_timestamp_us =
        g_next_input_timestamp_us != 0
            ? g_next_input_timestamp_us
            : (replaced_pending != PXA_ESP_SURFACE_NONE
                   ? surface->raster_draw_input_timestamps_us[replaced_pending]
                   : 0);
    pxa_raster_bindings_snapshot(&bindings, &surface->raster_bindings);
    surface->raster_draw_writing = (int8_t)mailbox_index;
    mailbox = surface->raster_draw_lists[mailbox_index];
    capacity = surface->raster_draw_capacities[mailbox_index];
    ++surface->writer_active;
    taskEXIT_CRITICAL(&g_surface_lock);

    pxa_raster_bindings_view(&bindings, raster_capabilities(), &resources);
    if (size > capacity) {
        replacement_capacity =
            ((uint32_t)size + PXA_ESP_RASTER_MAILBOX_GROW_BYTES - 1u) /
            PXA_ESP_RASTER_MAILBOX_GROW_BYTES *
            PXA_ESP_RASTER_MAILBOX_GROW_BYTES;
        if (replacement_capacity > PXA_RASTER_MAX_DRAW_BYTES)
            replacement_capacity = PXA_RASTER_MAX_DRAW_BYTES;
        replacement = heap_caps_malloc(
            replacement_capacity, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (replacement == NULL) {
            status = PXA_STATUS_RESOURCE_LIMIT;
        } else {
            surface_native_note_alloc(PXA_SURFACE_NATIVE_MAILBOX,
                                      replacement);
            mailbox = replacement;
            memcpy(mailbox, bytes, size);
            status = pxa_raster_validate_draw_list_detailed(
                mailbox, size, &target, &resources, &list, &rejection);
        }
    } else {
        memcpy(mailbox, bytes, size);
        status = pxa_raster_validate_draw_list_detailed(mailbox, size, &target,
                                                       &resources, &list, &rejection);
    }
    if (status == PXA_STATUS_OK)
        pxa_raster_bindings_prune_for_draw(&bindings, &list);

    taskENTER_CRITICAL(&g_surface_lock);
    --surface->writer_active;
    surface->raster_draw_writing = PXA_ESP_SURFACE_NONE;
    if (surface->magic != PXA_ESP_SURFACE_MAGIC || surface->closing) {
        destroy = surface->magic == PXA_ESP_SURFACE_MAGIC &&
                  !surface->writer_active && !surface->acquire_active;
        taskEXIT_CRITICAL(&g_surface_lock);
        pxa_raster_bindings_release(&bindings);
        surface_native_release(PXA_SURFACE_NATIVE_MAILBOX, replacement);
        if (destroy) destroy_surface(surface);
        return PXA_STATUS_CANCELLED;
    }
    if (status != PXA_STATUS_OK ||
        list.frame_id <= surface->last_frame_id) {
        if (status == PXA_STATUS_OK) rejection.reason = PXA_RASTER_REJECT_STALE;
        if (rejection.reason) surface->raster_telemetry.last_rejection = rejection;
        ++surface->raster_telemetry.rejected_lists;
        taskEXIT_CRITICAL(&g_surface_lock);
        pxa_raster_bindings_release(&bindings);
        surface_native_release(PXA_SURFACE_NATIVE_MAILBOX, replacement);
        return status != PXA_STATUS_OK ? status : PXA_STATUS_BAD_STATE;
    }
    if (replacement != NULL) {
        previous = surface->raster_draw_lists[mailbox_index];
        surface->raster_draw_lists[mailbox_index] = replacement;
        surface->raster_draw_capacities[mailbox_index] = replacement_capacity;
        replacement = NULL;
    }
    replaced_pending = surface->raster_draw_pending;
    if (replaced_pending != PXA_ESP_SURFACE_NONE) {
        dropped_bindings = surface->raster_frame_bindings[replaced_pending];
        memset(&surface->raster_frame_bindings[replaced_pending], 0, sizeof(dropped_bindings));
        ++surface->dropped_frames;
        ++surface->replaced_frames;
        ++surface->raster_telemetry.dropped_frames;
    }
    surface->raster_frame_bindings[mailbox_index] = bindings;
    surface->raster_draw_views[mailbox_index] = list;
    surface->raster_draw_frame_ids[mailbox_index] = list.frame_id;
    surface->raster_draw_input_timestamps_us[mailbox_index] =
        input_timestamp_us;
    surface->raster_draw_queued_us[mailbox_index] = submit_us;
    surface->raster_draw_pending = (int8_t)mailbox_index;
    surface->last_frame_id = list.frame_id;
    if (g_next_input_timestamp_us != 0) {
        const uint32_t elapsed = latency_us(g_next_input_timestamp_us,
                                            submit_us);
        record_latency(PXA_ESP_SURFACE_LATENCY_PRESENT, elapsed,
                       &g_input_metrics.sample_to_present_total_us,
                       &g_input_metrics.sample_to_present_max_us,
                       &g_input_metrics.sample_to_present_count);
    }
    g_next_input_timestamp_us = 0;
    ++surface->submitted_frames;
    ++surface->raster_telemetry.submitted_frames;
    taskEXIT_CRITICAL(&g_surface_lock);
    if (replaced_pending != PXA_ESP_SURFACE_NONE)
        pxa_raster_bindings_release(&dropped_bindings);
    surface_native_release(PXA_SURFACE_NATIVE_MAILBOX, previous);
    /* Do not rasterize on the submitting runtime task: the Guest call would
     * then block for the whole raster (measured 40 ms of a 73 ms frame on
     * esp32s31), serializing Guest frame building with Host raster work.
     * acquire_latest() materializes the queued list on the presenter side, so
     * the Guest builds the next frame while the raster and compose overlap. */
    notify_frame_ready();
    return PXA_STATUS_OK;
}

static pxa_status_t raster_query_surface(void *context,
                                         uint64_t provider_surface,
                                         pxa_raster_telemetry_t *telemetry) {
    pxa_esp_surface_t *surface =
        (pxa_esp_surface_t *)(uintptr_t)provider_surface;
    (void)context;
    if (surface == NULL || telemetry == NULL)
        return PXA_STATUS_INVALID_ARGUMENT;
    taskENTER_CRITICAL(&g_surface_lock);
    if (surface->magic != PXA_ESP_SURFACE_MAGIC || surface->closing ||
        (surface->flags & PXA_ESP_SURFACE_FLAG_GAME_RENDER) == 0) {
        taskEXIT_CRITICAL(&g_surface_lock);
        return PXA_STATUS_BAD_STATE;
    }
    *telemetry = surface->raster_telemetry;
    taskEXIT_CRITICAL(&g_surface_lock);
    return PXA_STATUS_OK;
}

static pxa_status_t configure_surface(
    void *context, uint64_t provider_surface,
    const pxa_surface_layer_t *layer) {
    pxa_esp_surface_t *surface =
        (pxa_esp_surface_t *)(uintptr_t)provider_surface;
    (void)context;
    if (surface == NULL || layer == NULL) return PXA_STATUS_INVALID_ARGUMENT;
    taskENTER_CRITICAL(&g_surface_lock);
    if (surface->magic != PXA_ESP_SURFACE_MAGIC || surface->closing) {
        taskEXIT_CRITICAL(&g_surface_lock);
        return PXA_STATUS_BAD_STATE;
    }
    surface->layer = *layer;
    taskEXIT_CRITICAL(&g_surface_lock);
    notify_frame_ready();
    return PXA_STATUS_OK;
}

static pxa_status_t configure_opaque_ui_regions_surface(
    void *context, uint64_t provider_surface,
    const pxa_surface_damage_rect_t *regions, uint8_t region_count) {
    pxa_esp_surface_t *surface =
        (pxa_esp_surface_t *)(uintptr_t)provider_surface;
    (void)context;
    if (surface == NULL ||
        (region_count != 0 && regions == NULL) ||
        region_count > PXA_SURFACE_MAX_OPAQUE_UI_REGIONS)
        return PXA_STATUS_INVALID_ARGUMENT;
    taskENTER_CRITICAL(&g_surface_lock);
    if (surface->magic != PXA_ESP_SURFACE_MAGIC || surface->closing) {
        taskEXIT_CRITICAL(&g_surface_lock);
        return PXA_STATUS_BAD_STATE;
    }
    if (region_count != 0)
        memcpy(surface->opaque_ui_regions, regions,
               (size_t)region_count * sizeof(regions[0]));
    surface->opaque_ui_region_count = region_count;
    taskEXIT_CRITICAL(&g_surface_lock);
    notify_frame_ready();
    return PXA_STATUS_OK;
}

static pxa_status_t query_surface(void *context, uint64_t provider_surface,
                                  pxa_surface_state_t *state) {
    pxa_esp_surface_t *surface =
        (pxa_esp_surface_t *)(uintptr_t)provider_surface;
    pxa_esp_surface_ui_alpha_provider_fn ui_alpha_provider;
    void *ui_alpha_provider_context;
    pxa_esp_surface_ui_alpha_plane_t ui_alpha_plane;
    (void)context;
    if (surface == NULL || state == NULL) return PXA_STATUS_INVALID_ARGUMENT;
    taskENTER_CRITICAL(&g_surface_lock);
    if (surface->magic != PXA_ESP_SURFACE_MAGIC || surface->closing) {
        taskEXIT_CRITICAL(&g_surface_lock);
        return PXA_STATUS_BAD_STATE;
    }
    state->submitted_frames = surface->submitted_frames;
    state->presented_frames = surface->presented_frames;
    state->dropped_frames = surface->dropped_frames;
    state->replaced_frames = surface->replaced_frames;
    state->released_frames = surface->released_frames;
    state->free_buffers = free_buffer_count(surface);
    state->flags = PXA_SURFACE_STATE_FLAG_SUPPORTS_OPAQUE_UI_REGIONS |
                   PXA_SURFACE_STATE_FLAG_SUPPORTS_ALPHA_COMPOSITING;
    if (PXA_ESP_SURFACE_GUEST_MAPPING_SUPPORTED)
        state->flags |= PXA_SURFACE_STATE_FLAG_SUPPORTS_GUEST_MAPPED;
    ui_alpha_provider = g_ui_alpha_provider;
    ui_alpha_provider_context = g_ui_alpha_provider_context;
    taskEXIT_CRITICAL(&g_surface_lock);
    memset(&ui_alpha_plane, 0, sizeof(ui_alpha_plane));
    if (ui_alpha_provider != NULL &&
        ui_alpha_provider(ui_alpha_provider_context, &ui_alpha_plane) &&
        ui_alpha_plane.visible && ui_alpha_plane.pixels != NULL &&
        ui_alpha_plane.alpha != NULL && ui_alpha_plane.width != 0 &&
        ui_alpha_plane.height != 0) {
        state->flags |= PXA_SURFACE_STATE_FLAG_UI_ALPHA_PLANE_ACTIVE;
    }
    return PXA_STATUS_OK;
}

static void close_surface(void *context, uint64_t provider_surface) {
    pxa_esp_surface_t *surface =
        (pxa_esp_surface_t *)(uintptr_t)provider_surface;
    int destroy;
    (void)context;
    if (surface == NULL) return;
    taskENTER_CRITICAL(&g_surface_lock);
    if (surface->magic != PXA_ESP_SURFACE_MAGIC) {
        taskEXIT_CRITICAL(&g_surface_lock);
        return;
    }
    surface->closing = 1;
    surface->layer.visible = 0;
    if (g_surface == surface) {
        g_surface = NULL;
        g_next_input_timestamp_us = 0;
        g_direct_resume_barrier = false;
        g_direct_resume_after_frame_id = 0;
    }
    destroy = !surface->writer_active && !surface->acquire_active;
    taskEXIT_CRITICAL(&g_surface_lock);
    notify_frame_ready();
    if (destroy) destroy_surface(surface);
}

void pxa_esp_surface_backend(pxa_surface_backend_t *backend) {
    if (backend == NULL) return;
    memset(backend, 0, sizeof(*backend));
    backend->struct_size = sizeof(*backend);
    backend->create = create_surface;
    backend->write = write_surface;
    backend->queue = queue_surface;
    backend->queue_ordered = queue_surface_ordered;
    backend->stage = stage_producer_surface;
    backend->configure = configure_surface;
    backend->configure_opaque_ui_regions = configure_opaque_ui_regions_surface;
    backend->query = query_surface;
    backend->close = close_surface;
    backend->register_buffers = register_surface_buffers;
    backend->acquire_buffer = acquire_surface_buffer;
    backend->present_buffer = present_surface_buffer;
    backend->peek_release = peek_surface_release;
    backend->consume_release = consume_surface_release;
}

static pxa_status_t create_game_render_context(
    void *context, const pxa_game_render_desc_t *desc,
    uint64_t *provider_context, uint32_t *capabilities) {
    pxa_surface_desc_t surface_desc;
    pxa_surface_layer_t layer;
    uint32_t stride;
    pxa_status_t status;
    if (desc == NULL || provider_context == NULL || capabilities == NULL)
        return PXA_STATUS_INVALID_ARGUMENT;
    memset(&surface_desc, 0, sizeof(surface_desc));
    surface_desc.width = desc->width;
    surface_desc.height = desc->height;
    surface_desc.format = PXA_SURFACE_FORMAT_RGB565;
    surface_desc.buffer_count = desc->buffer_count;
    surface_desc.flags = PXA_ESP_SURFACE_FLAG_GAME_RENDER;
    if (desc->flags & PXA_GAME_RENDER_FLAG_BORROW_COMMANDS)
        surface_desc.flags |= PXA_ESP_SURFACE_FLAG_BORROW_COMMANDS;
    if (desc->scratch_mode == PXA_GAME_RENDER_SCRATCH_NONE)
        surface_desc.flags |= PXA_ESP_SURFACE_FLAG_RASTER_NO_SCRATCH;
    else if (desc->scratch_mode == PXA_GAME_RENDER_SCRATCH_COVERAGE_2BIT)
        surface_desc.flags |= PXA_ESP_SURFACE_FLAG_RASTER_COVERAGE;
    else if (desc->scratch_mode != PXA_GAME_RENDER_SCRATCH_DEPTH16)
        return PXA_STATUS_UNSUPPORTED;
    if ((desc->flags & PXA_GAME_RENDER_FLAG_PREFER_DIRECT_SCANOUT) != 0)
        surface_desc.flags |= PXA_SURFACE_FLAG_PREFER_DIRECT_SCANOUT;
    status = create_surface_with_raster_capacity(
        context, &surface_desc, provider_context, &stride,
        desc->max_draw_bytes);
    if (status != PXA_STATUS_OK) return status;
    memset(&layer, 0, sizeof(layer));
    layer.width = desc->width;
    layer.height = desc->height;
    layer.visible = 1;
    status = configure_surface(context, *provider_context, &layer);
    if (status != PXA_STATUS_OK) {
        close_surface(context, *provider_context);
        *provider_context = 0;
        return status;
    }
#if CONFIG_PXA_PARALLEL_RASTER
    (void)ensure_raster_worker();
#endif
    *capabilities = raster_capabilities();
    return PXA_STATUS_OK;
}

pxa_status_t pxa_esp_game_render_execute_compute(void *context,
    const pxa_raster_compute_t *batch) {
    (void)context;
#if PXA_PRIORITY_TILE_TRACE
    static uint32_t tile_calls, tile_worker, tile_stolen, tile_unaligned;
    int trace_tile = batch->kind == PXA_RASTER_COMPUTE_PRIORITY_TILES;
#endif
    taskENTER_CRITICAL(&g_surface_lock);
    if (g_materialize_active) {
        taskEXIT_CRITICAL(&g_surface_lock);
        return PXA_STATUS_WOULD_BLOCK;
    }
    g_materialize_active = true;
    taskEXIT_CRITICAL(&g_surface_lock);
#if CONFIG_PXA_RENDER_ACCEL_INDEX8
    if (batch->kind == PXA_RASTER_COMPUTE_BLIT &&
        !batch->state.blit.cursor &&
        batch->state.blit.target_width == batch->state.blit.source_width &&
        batch->state.blit.target_height == batch->state.blit.source_height &&
        batch->state.blit.source_pitch == batch->state.blit.source_width &&
        batch->state.blit.target_pitch == (uint32_t)batch->state.blit.target_width * 2u &&
        (batch->state.blit.exact_sampling ||
         (batch->state.blit.target_width == 320 && batch->state.blit.target_height == 240)) &&
        pxa_render_index8_rgb565((uint16_t *)batch->target, batch->state.blit.pixels,
            (const uint16_t *)batch->state.blit.palette,
            batch->state.blit.target_width, batch->state.blit.target_height)) {
        taskENTER_CRITICAL(&g_surface_lock);
        g_materialize_active = false;
        taskEXIT_CRITICAL(&g_surface_lock);
        return PXA_STATUS_OK;
    }
#endif
#if CONFIG_PXA_PARALLEL_RASTER
    pxa_esp_raster_worker_t *worker = ensure_raster_worker();
    /* Avoid waking the second core for very small surfaces. The split is a
     * cache-line boundary in native memory, preventing false sharing. */
    if (worker && batch->pixels >= 2048) {
        uintptr_t base = (uintptr_t)batch->target;
        uint32_t midpoint = pxa_raster_compute_split_hint(batch,
            128);
        uint32_t split = (uint32_t)(((base + midpoint) &
                                     ~(uintptr_t)63u) - base);
        if (split && split < batch->target_bytes &&
            pxa_raster_compute_partition_safe(batch, split, 64)) {
            g_raster_worker_job.compute_batch = batch;
            g_raster_worker_job.byte_begin = split;
            g_raster_worker_job.byte_end = batch->target_bytes;
            start_worker_job(worker);
            pxa_raster_compute_execute_range(batch, 0, split);
            int parallel = finish_worker_job(worker);
            (void)parallel;
#if PXA_PRIORITY_TILE_TRACE
            if (trace_tile) {
                if (parallel) ++tile_worker;
                else ++tile_stolen;
            }
#endif
        } else {
#if PXA_PRIORITY_TILE_TRACE
            if (trace_tile) ++tile_unaligned;
#endif
            pxa_raster_compute_execute_range(batch, 0, batch->target_bytes);
        }
    } else
#endif
        pxa_raster_compute_execute_range(batch, 0, batch->target_bytes);
    taskENTER_CRITICAL(&g_surface_lock);
    g_materialize_active = false;
    taskEXIT_CRITICAL(&g_surface_lock);
#if PXA_PRIORITY_TILE_TRACE
    if (trace_tile && (++tile_calls == 1 || !(tile_calls & 1023u))) {
        ESP_LOGI(PXA_ESP_SURFACE_TAG,
            "Tile ranges: calls=%u worker=%u stolen=%u unaligned=%u color_mod64=%u depth_mod64=%u",
            (unsigned)tile_calls, (unsigned)tile_worker, (unsigned)tile_stolen,
            (unsigned)tile_unaligned, (unsigned)((uintptr_t)batch->state.tiles.color & 63u),
            (unsigned)((uintptr_t)batch->target & 63u));
    }
#endif
    return PXA_STATUS_OK;
}

void pxa_esp_game_render_backend(pxa_game_render_backend_t *backend) {
    if (backend == NULL) return;
    memset(backend, 0, sizeof(*backend));
    backend->struct_size = sizeof(*backend);
    backend->create = create_game_render_context;
    backend->upload = raster_upload_surface;
    backend->submit = raster_submit_surface;
    backend->query = raster_query_surface;
    backend->close = close_surface;
    backend->bind_assets = raster_bind_assets;
}

bool pxa_esp_game_render_set_scale_profile(uint8_t supported_scale_mask,
                                           uint8_t default_scale) {
    if (default_scale == 0 || default_scale > PXA_GAME_RENDER_MAX_SCALE ||
        (supported_scale_mask & ~PXA_GAME_RENDER_KNOWN_SCALE_MASK) != 0 ||
        (supported_scale_mask &
         PXA_GAME_RENDER_SCALE_MASK(default_scale)) == 0)
        return false;
    taskENTER_CRITICAL(&g_surface_lock);
    g_game_render_scale_profile.supported_scale_mask = supported_scale_mask;
    g_game_render_scale_profile.default_scale = default_scale;
    taskEXIT_CRITICAL(&g_surface_lock);
    return true;
}

void pxa_esp_game_render_get_scale_profile(
    pxa_game_render_target_profile_t *profile) {
    if (profile == NULL) return;
    taskENTER_CRITICAL(&g_surface_lock);
    *profile = g_game_render_scale_profile;
    taskEXIT_CRITICAL(&g_surface_lock);
}

void pxa_esp_surface_set_frame_ready_callback(
    pxa_esp_surface_frame_ready_fn callback, void *context) {
    taskENTER_CRITICAL(&g_surface_lock);
    g_notify = callback;
    g_notify_context = context;
    taskEXIT_CRITICAL(&g_surface_lock);
}

void pxa_esp_surface_set_raster_ready_callback(
    pxa_esp_surface_frame_ready_fn callback, void *context) {
    taskENTER_CRITICAL(&g_surface_lock);
    g_raster_notify = callback;
    g_raster_notify_context = context;
    taskEXIT_CRITICAL(&g_surface_lock);
}

void pxa_esp_surface_set_release_ready_callback(
    pxa_esp_surface_frame_ready_fn callback, void *context) {
    taskENTER_CRITICAL(&g_surface_lock);
    g_release_notify = callback;
    g_release_notify_context = context;
    taskEXIT_CRITICAL(&g_surface_lock);
}

void pxa_esp_surface_set_ui_alpha_provider(
    pxa_esp_surface_ui_alpha_provider_fn callback, void *context) {
    taskENTER_CRITICAL(&g_surface_lock);
    g_ui_alpha_provider = callback;
    g_ui_alpha_provider_context = context;
    taskEXIT_CRITICAL(&g_surface_lock);
    notify_frame_ready();
}

void pxa_esp_surface_set_system_alpha_provider(
    pxa_esp_surface_ui_alpha_provider_fn callback, void *context) {
    taskENTER_CRITICAL(&g_surface_lock);
    g_system_alpha_provider = callback;
    g_system_alpha_provider_context = context;
    taskEXIT_CRITICAL(&g_surface_lock);
    notify_frame_ready();
}

void pxa_esp_surface_set_fill_bands_callback(
    pxa_esp_surface_fill_bands_fn callback, void *context) {
    taskENTER_CRITICAL(&g_surface_lock);
    g_fill_bands = callback;
    g_fill_bands_context = context;
    taskEXIT_CRITICAL(&g_surface_lock);
}

void pxa_esp_surface_require_composition(void) {
    /* A retained Canvas already invalidates its damaged LVGL rectangles.
     * A frame-ready callback also asks the board to repaint the whole display
     * when it cannot acquire a direct frame. Only a live Surface needs that
     * second path, including when its last frame is paused under a new HUD.
     * New surfaces reset their composition state at creation. */
    taskENTER_CRITICAL(&g_surface_lock);
    const bool compose = g_surface != NULL && !g_surface->closing;
    if (compose) g_composition_required = true;
    taskEXIT_CRITICAL(&g_surface_lock);
    if (compose) notify_frame_ready();
}

bool pxa_esp_surface_composition_required(void) {
    bool required;
    bool ui_required;
    pxa_esp_surface_ui_alpha_provider_fn ui_alpha_provider;
    void *ui_alpha_provider_context;
    pxa_esp_surface_ui_alpha_plane_t ui_alpha_plane;
    pxa_esp_surface_ui_alpha_provider_fn system_alpha_provider;
    void *system_alpha_provider_context;
    pxa_esp_surface_ui_alpha_plane_t system_alpha_plane;
    taskENTER_CRITICAL(&g_surface_lock);
    required = g_system_overlay_visible || g_power_overlay_visible ||
               (g_runtime_modal_count != 0 && g_system_alpha_provider == NULL);
    ui_required = g_composition_required;
    ui_alpha_provider = g_ui_alpha_provider;
    ui_alpha_provider_context = g_ui_alpha_provider_context;
    system_alpha_provider = g_system_alpha_provider;
    system_alpha_provider_context = g_system_alpha_provider_context;
    taskEXIT_CRITICAL(&g_surface_lock);
    if (required) return true;
    if (ui_required) {
        if (ui_alpha_provider == NULL) return true;
        memset(&ui_alpha_plane, 0, sizeof(ui_alpha_plane));
        if (!ui_alpha_provider(ui_alpha_provider_context, &ui_alpha_plane))
            return true;
        required = ui_alpha_plane.visible && ui_alpha_plane.pixels != NULL &&
                   ui_alpha_plane.alpha != NULL && ui_alpha_plane.width != 0 &&
                   ui_alpha_plane.height != 0;
    }
    if (!required && system_alpha_provider != NULL) {
        memset(&system_alpha_plane, 0, sizeof(system_alpha_plane));
        if (!system_alpha_provider(system_alpha_provider_context,
                                   &system_alpha_plane)) return true;
        required = system_alpha_plane.visible;
    }
    return required;
}

void pxa_esp_surface_set_system_overlay_visible(bool visible) {
    bool changed;
    taskENTER_CRITICAL(&g_surface_lock);
    changed = g_system_overlay_visible != visible;
    g_system_overlay_visible = visible;
    if (changed && !visible && g_surface != NULL) {
        g_direct_resume_barrier = true;
        g_direct_resume_after_frame_id = latest_frame_id_locked(g_surface);
    }
    taskEXIT_CRITICAL(&g_surface_lock);
    if (changed) notify_frame_ready();
}

void pxa_esp_surface_set_power_overlay_visible(bool visible) {
    bool changed;
    taskENTER_CRITICAL(&g_surface_lock);
    changed = g_power_overlay_visible != visible;
    g_power_overlay_visible = visible;
    if (changed && !visible && g_surface != NULL) {
        g_direct_resume_barrier = true;
        g_direct_resume_after_frame_id = latest_frame_id_locked(g_surface);
    }
    taskEXIT_CRITICAL(&g_surface_lock);
    if (changed) notify_frame_ready();
}

void pxa_esp_surface_runtime_modal_enter(void) {
    bool changed = false;
    taskENTER_CRITICAL(&g_surface_lock);
    if (g_runtime_modal_count != UINT32_MAX) {
        changed = g_runtime_modal_count == 0;
        ++g_runtime_modal_count;
    }
    taskEXIT_CRITICAL(&g_surface_lock);
    if (changed) notify_frame_ready();
}

void pxa_esp_surface_runtime_modal_leave(void) {
    bool changed = false;
    taskENTER_CRITICAL(&g_surface_lock);
    if (g_runtime_modal_count != 0) {
        --g_runtime_modal_count;
        changed = g_runtime_modal_count == 0;
        if (changed && g_surface != NULL) {
            g_direct_resume_barrier = true;
            g_direct_resume_after_frame_id = latest_frame_id_locked(g_surface);
        }
    }
    taskEXIT_CRITICAL(&g_surface_lock);
    if (changed) notify_frame_ready();
}

static void set_visibility_gate(bool *gate, bool visible) {
    bool changed;
    bool effective;
    taskENTER_CRITICAL(&g_surface_lock);
    effective = g_host_visible && g_display_unlocked && g_presentation_visible &&
                !g_debug_install_hidden;
    *gate = visible;
    bool now_visible = g_host_visible && g_display_unlocked && g_presentation_visible &&
                       !g_debug_install_hidden;
    changed = effective != now_visible;
    if (changed && now_visible && g_surface != NULL) {
        g_direct_resume_barrier = true;
        g_direct_resume_after_frame_id = latest_frame_id_locked(g_surface);
    }
    if (!now_visible) {
        g_next_input_timestamp_us = 0;
        if (g_surface != NULL) {
            g_surface->pending_input_timestamp_us = 0;
            g_surface->current_input_timestamp_us = 0;
            g_surface->acquired_input_timestamp_us = 0;
        }
    }
    taskEXIT_CRITICAL(&g_surface_lock);
    if (changed) notify_frame_ready();
}

void pxa_esp_surface_set_host_visible(bool visible) {
    set_visibility_gate(&g_host_visible, visible);
}

void pxa_esp_surface_set_display_unlocked(bool unlocked) {
    set_visibility_gate(&g_display_unlocked, unlocked);
}

void pxa_esp_surface_set_presentation_visible(bool visible) {
    set_visibility_gate(&g_presentation_visible, visible);
}

void pxa_esp_surface_set_debug_install_visible(bool visible) {
    set_visibility_gate(&g_debug_install_hidden, visible);
}

bool pxa_esp_surface_try_resume_direct_scanout(uint64_t frame_id) {
    bool allowed;
    taskENTER_CRITICAL(&g_surface_lock);
    allowed = g_surface != NULL && frame_id != 0 && g_host_visible &&
              g_display_unlocked && g_presentation_visible && !g_debug_install_hidden &&
              !g_system_overlay_visible && !g_power_overlay_visible &&
              g_runtime_modal_count == 0 &&
              (!g_direct_resume_barrier ||
               frame_id > g_direct_resume_after_frame_id);
    if (allowed) {
        g_direct_resume_barrier = false;
        g_direct_resume_after_frame_id = 0;
    }
    taskEXIT_CRITICAL(&g_surface_lock);
    return allowed;
}

void pxa_esp_surface_note_input_sample(uint64_t timestamp_us) {
    taskENTER_CRITICAL(&g_surface_lock);
    g_next_input_timestamp_us = timestamp_us;
    taskEXIT_CRITICAL(&g_surface_lock);
}

static void record_input_delivery_locked(uint32_t elapsed) {
    record_latency(PXA_ESP_SURFACE_LATENCY_GUEST, elapsed,
                   &g_input_metrics.sample_to_guest_total_us,
                   &g_input_metrics.sample_to_guest_max_us,
                   &g_input_metrics.sample_to_guest_count);
}

void pxa_esp_surface_note_input_delivered(uint64_t timestamp_us,
                                          uint64_t delivered_us) {
    if (timestamp_us == 0) return;
    const uint32_t elapsed = latency_us(timestamp_us, delivered_us);
    taskENTER_CRITICAL(&g_surface_lock);
    record_input_delivery_locked(elapsed);
    taskEXIT_CRITICAL(&g_surface_lock);
}

void pxa_esp_surface_note_pointer_delivered(uint64_t timestamp_us,
                                            uint64_t delivered_us) {
    const uint32_t elapsed = latency_us(timestamp_us, delivered_us);
    taskENTER_CRITICAL(&g_surface_lock);
    g_next_input_timestamp_us = timestamp_us;
    if (timestamp_us != 0) record_input_delivery_locked(elapsed);
    taskEXIT_CRITICAL(&g_surface_lock);
}

static void note_frame_presented_locked(uint64_t timestamp_us, uint64_t presented_us) {
    const uint32_t elapsed = latency_us(timestamp_us, presented_us);
    if (g_acquired_surface != NULL &&
        (g_acquired_surface->flags & PXA_ESP_SURFACE_FLAG_GAME_RENDER) != 0 &&
        g_acquired_surface->acquired >= 0) {
        const uint64_t ready_us = g_acquired_surface->raster_buffer_ready_us[
            (uint8_t)g_acquired_surface->acquired];
        if (ready_us != 0 && presented_us >= ready_us) {
            g_acquired_surface->raster_telemetry.present_us +=
                presented_us - ready_us;
            g_acquired_surface->raster_buffer_ready_us[
                (uint8_t)g_acquired_surface->acquired] = 0;
        }
    }
    if (timestamp_us != 0)
        record_latency(PXA_ESP_SURFACE_LATENCY_VISIBLE, elapsed,
                       &g_input_metrics.sample_to_visible_total_us,
                       &g_input_metrics.sample_to_visible_max_us,
                       &g_input_metrics.sample_to_visible_count);
}

void pxa_esp_surface_note_frame_presented(uint64_t timestamp_us,
                                          uint64_t presented_us) {
    taskENTER_CRITICAL(&g_surface_lock);
    note_frame_presented_locked(timestamp_us, presented_us);
    taskEXIT_CRITICAL(&g_surface_lock);
}

static void perf_note_present_locked(uint64_t presented_us) {
    if (presented_us < g_perf->window_started_us ||
        presented_us <= g_perf->last_present_us) return;
    ++g_perf->info.completed_frames;
    if (g_perf->last_present_us != 0) {
        const uint32_t interval = latency_us(g_perf->last_present_us, presented_us);
        if (interval > g_perf->info.max_interval_us)
            g_perf->info.max_interval_us = interval;
        if (g_perf->info.present_interval_count < PXA_ESP_SURFACE_PERF_CAPACITY)
            g_perf->present_interval_us[g_perf->info.present_interval_count++] = interval;
        else
            ++g_perf->info.present_interval_overflow;
    } else {
        g_perf->info.first_delay_us = latency_us(g_perf->window_started_us, presented_us);
    }
    g_perf->last_present_us = presented_us;
}

void pxa_esp_surface_note_display_frame_presented(uint64_t presented_us) {
    if (presented_us == 0) return;
    taskENTER_CRITICAL(&g_surface_lock);
    if (g_perf != NULL && g_perf->active && g_perf->info.display_mode)
        perf_note_present_locked(presented_us);
    taskEXIT_CRITICAL(&g_surface_lock);
}

static void perf_note_game_locked(uint64_t frame_id, uint64_t presented_us) {
    if (g_perf->surface != g_surface) {
        g_perf->info.surface_changed = 1;
    } else if (frame_id != g_perf->last_present_frame_id) {
        perf_note_present_locked(presented_us);
        g_perf->last_present_frame_id = frame_id;
    }
}

void pxa_esp_surface_note_game_frame_presented(uint64_t frame_id,
                                               uint64_t presented_us) {
    if (frame_id == 0 || presented_us == 0) return;
    taskENTER_CRITICAL(&g_surface_lock);
    if (g_perf != NULL && g_perf->active && !g_perf->info.display_mode)
        perf_note_game_locked(frame_id, presented_us);
    taskEXIT_CRITICAL(&g_surface_lock);
}

static void note_raster_presented_locked(uint64_t frame_id, uint64_t input_timestamp_us,
                                         uint64_t presented_us, uint32_t elapsed_us) {
    if (g_surface == NULL || g_surface->closing ||
        (g_surface->flags & PXA_ESP_SURFACE_FLAG_GAME_RENDER) == 0 ||
        frame_id <= g_surface->raster_presented_frame_id)
        return;
    g_surface->raster_presented_frame_id = frame_id;
    g_surface->raster_telemetry.present_us += elapsed_us;
    if (input_timestamp_us != 0)
        record_latency(PXA_ESP_SURFACE_LATENCY_VISIBLE,
                       latency_us(input_timestamp_us, presented_us),
                       &g_input_metrics.sample_to_visible_total_us,
                       &g_input_metrics.sample_to_visible_max_us,
                       &g_input_metrics.sample_to_visible_count);
}

void pxa_esp_surface_note_raster_frame_presented(uint64_t frame_id,
                                                 uint64_t input_timestamp_us,
                                                 uint64_t presented_us,
                                                 uint32_t elapsed_us) {
    taskENTER_CRITICAL(&g_surface_lock);
    note_raster_presented_locked(frame_id, input_timestamp_us, presented_us, elapsed_us);
    taskEXIT_CRITICAL(&g_surface_lock);
}

void pxa_esp_surface_note_panel_presented(uint64_t frame_id, uint64_t input_timestamp_us,
                                          uint32_t raster_ready_tick_us, uint64_t presented_us) {
    if (presented_us == 0) return;
    taskENTER_CRITICAL(&g_surface_lock);
    if (g_perf != NULL && g_perf->active) {
        if (g_perf->info.display_mode) perf_note_present_locked(presented_us);
        else if (frame_id != 0) perf_note_game_locked(frame_id, presented_us);
    }
    if (frame_id != 0 && raster_ready_tick_us != 0)
        note_raster_presented_locked(frame_id, input_timestamp_us, presented_us,
                                     (uint32_t)presented_us - raster_ready_tick_us);
    else
        note_frame_presented_locked(input_timestamp_us, presented_us);
    taskEXIT_CRITICAL(&g_surface_lock);
}

static void take_input_metrics(
    pxa_esp_surface_input_metrics_t *metrics, bool display_consumer) {
    if (metrics == NULL) return;
    taskENTER_CRITICAL(&g_surface_lock);
    /* Explicit PERF windows own the counters. The periodic presenter must
     * not drain part of a test window, even when its logs are disabled. */
    if (display_consumer && g_perf != NULL && g_perf->active) {
        *metrics = (pxa_esp_surface_input_metrics_t){0};
        taskEXIT_CRITICAL(&g_surface_lock);
        return;
    }
    g_input_metrics.sample_to_guest_p95_us = latency_p95_us(
        PXA_ESP_SURFACE_LATENCY_GUEST,
        g_input_metrics.sample_to_guest_count,
        g_input_metrics.sample_to_guest_max_us);
    g_input_metrics.sample_to_present_p95_us = latency_p95_us(
        PXA_ESP_SURFACE_LATENCY_PRESENT,
        g_input_metrics.sample_to_present_count,
        g_input_metrics.sample_to_present_max_us);
    g_input_metrics.sample_to_visible_p95_us = latency_p95_us(
        PXA_ESP_SURFACE_LATENCY_VISIBLE,
        g_input_metrics.sample_to_visible_count,
        g_input_metrics.sample_to_visible_max_us);
    *metrics = g_input_metrics;
    memset(&g_input_metrics, 0, sizeof(g_input_metrics));
    memset(g_input_latency_histograms, 0,
           sizeof(g_input_latency_histograms));
    taskEXIT_CRITICAL(&g_surface_lock);
}

void pxa_esp_surface_take_input_metrics(
    pxa_esp_surface_input_metrics_t *metrics) {
    take_input_metrics(metrics, false);
}

void pxa_esp_surface_take_display_input_metrics(
    pxa_esp_surface_input_metrics_t *metrics) {
    take_input_metrics(metrics, true);
}

static void execute_raster_draw_list(
    const uint8_t *bytes, const pxa_raster_draw_list_view_t *list,
    const pxa_raster_target_t *target,
    const pxa_raster_resources_t *resources,
    pxa_raster_telemetry_t *telemetry, uint32_t *main_us,
    uint32_t *worker_us, uint16_t *split_row) {
    uint64_t main_started_us;
    *main_us = 0;
    *worker_us = 0;
    *split_row = target->height;
#if CONFIG_PXA_PARALLEL_RASTER
    pxa_esp_raster_worker_t *worker = ensure_raster_worker();
    if (worker != NULL && target->height >= 2) {
        const uint16_t split = current_raster_split(target->height);
        *split_row = split;
        /* The handoff publishes these immutable inputs. finish_worker_job()
         * fences the reader before the caller's stack or frame lease expires. */
        g_raster_worker_job.compute_batch = NULL;
        g_raster_worker_job.bytes = bytes;
        g_raster_worker_job.list = list;
        g_raster_worker_job.target = target;
        g_raster_worker_job.resources = resources;
        g_raster_worker_job.row_begin = split;
        g_raster_worker_job.row_end = target->height;
        start_worker_job(worker);

        main_started_us = (uint64_t)esp_timer_get_time();
        execute_surface_raster_rows(bytes, list, target, resources, 0,
                                          split, telemetry);
        *main_us = latency_us(main_started_us,
                              (uint64_t)esp_timer_get_time());
        if (finish_worker_job(worker)) *worker_us = g_raster_worker_job.elapsed_us;
        else {
            *main_us = latency_us(main_started_us, (uint64_t)esp_timer_get_time());
            *split_row = target->height;
        }
        telemetry->covered_pixels +=
            g_raster_worker_job.telemetry.covered_pixels;
        telemetry->last_covered_pixels +=
            g_raster_worker_job.telemetry.last_covered_pixels;
        update_raster_split(target->height, split, *main_us, *worker_us);
        return;
    }
#endif
    main_started_us = (uint64_t)esp_timer_get_time();
    execute_surface_raster_rows(bytes, list, target, resources, 0,
                                target->height, telemetry);
    *main_us = latency_us(main_started_us, (uint64_t)esp_timer_get_time());
}

static bool render_raster_draw(pxa_esp_surface_t *borrowed_surface,
    const uint8_t *borrowed_bytes, size_t borrowed_size, pxa_status_t *result,
    bool for_preview) {
    pxa_esp_surface_t *surface;
    pxa_raster_resources_t resources;
    pxa_raster_bindings_t bindings;
    pxa_raster_target_t target;
    pxa_raster_draw_list_view_t list;
    pxa_raster_telemetry_t frame_telemetry;
    const uint8_t *draw_bytes;
    uint64_t frame_id;
    uint64_t input_timestamp_us;
    uint64_t queued_us;
    uint64_t started_us;
    uint64_t finished_us;
    int draw_index;
    int buffer_index = PXA_ESP_SURFACE_NONE;
    int destroy = 0;
    int log_telemetry = 0;
    uint64_t submitted_frames = 0;
    uint64_t rendered_frames = 0;
    uint64_t visible_frames = 0;
    uint64_t dropped_frames = 0;
    uint64_t queue_wait_us = 0;
    uint64_t present_us = 0;
    uint32_t raster_us = 0;
    uint32_t draw_list_bytes = 0;
    uint32_t covered_pixels = 0;
    uint32_t mailbox_capacity_0 = 0;
    uint32_t mailbox_capacity_1 = 0;
    uint32_t main_us = 0;
    uint32_t worker_us = 0;
    uint16_t split_row = 0;
    uint8_t candidate;

    taskENTER_CRITICAL(&g_surface_lock);
    surface = borrowed_surface != NULL ? borrowed_surface : g_surface;
    if (g_materialize_active || !g_host_visible || !g_display_unlocked || g_debug_install_hidden ||
        (!g_presentation_visible && !for_preview) || surface == NULL || surface->closing ||
        !surface->layer.visible ||
        (for_preview && (g_presentation_visible ||
            surface->current != PXA_ESP_SURFACE_NONE || surface->pending != PXA_ESP_SURFACE_NONE)) ||
        (surface->flags & PXA_ESP_SURFACE_FLAG_GAME_RENDER) == 0 ||
        (borrowed_bytes == NULL && surface->raster_draw_pending == PXA_ESP_SURFACE_NONE) ||
        surface->raster_draw_rendering != PXA_ESP_SURFACE_NONE) {
        taskEXIT_CRITICAL(&g_surface_lock);
        return false;
    }
    for (candidate = 0; candidate < surface->buffer_count; ++candidate) {
        if (buffer_is_free(surface, candidate)) {
            buffer_index = candidate;
            break;
        }
    }
    if (buffer_index == PXA_ESP_SURFACE_NONE) {
        taskEXIT_CRITICAL(&g_surface_lock);
        return false;
    }
    g_materialize_active = true;
    draw_index = borrowed_bytes != NULL ? 0 : surface->raster_draw_pending;
    surface->raster_draw_rendering = (int8_t)draw_index;
    surface->writing = (int8_t)buffer_index;
    ++surface->writer_active;
    if (borrowed_bytes != NULL) {
        draw_bytes = borrowed_bytes;
        queued_us = (uint64_t)esp_timer_get_time();
        input_timestamp_us = g_next_input_timestamp_us;
        pxa_raster_bindings_snapshot(&bindings, &surface->raster_bindings);
    } else {
        surface->raster_draw_pending = PXA_ESP_SURFACE_NONE;
        draw_bytes = surface->raster_draw_lists[draw_index];
        list = surface->raster_draw_views[draw_index];
        frame_id = surface->raster_draw_frame_ids[draw_index];
        input_timestamp_us = surface->raster_draw_input_timestamps_us[draw_index];
        queued_us = surface->raster_draw_queued_us[draw_index];
        bindings = surface->raster_frame_bindings[draw_index];
        memset(&surface->raster_frame_bindings[draw_index], 0, sizeof(bindings));
    }
    target.pixels = (uint16_t *)surface->buffers[buffer_index];
    target.depth_pixels = surface->raster_depth_buffer;
    target.scratch_mode = surface->raster_scratch_mode;
    target.stride_pixels = surface->stride_bytes / sizeof(uint16_t);
    target.depth_stride_pixels = surface->width;
    target.width = surface->width;
    target.height = surface->height;
    target.prefilled_commands = 0;
    taskEXIT_CRITICAL(&g_surface_lock);

    pxa_raster_bindings_view(&bindings, raster_capabilities(), &resources);
    if (borrowed_bytes != NULL) {
        pxa_raster_rejection_t rejection;
        pxa_status_t status = pxa_raster_validate_draw_list_detailed(
            borrowed_bytes, borrowed_size, &target, &resources, &list, &rejection);
        taskENTER_CRITICAL(&g_surface_lock);
        if (surface->closing) status = PXA_STATUS_CANCELLED;
        else if (status == PXA_STATUS_OK && list.frame_id <= surface->last_frame_id) {
            status = PXA_STATUS_BAD_STATE;
            rejection.reason = PXA_RASTER_REJECT_STALE;
        }
        if (status != PXA_STATUS_OK) {
            if (rejection.reason) surface->raster_telemetry.last_rejection = rejection;
            ++surface->raster_telemetry.rejected_lists;
            g_materialize_active = false;
            --surface->writer_active;
            surface->writing = PXA_ESP_SURFACE_NONE;
            surface->raster_draw_rendering = PXA_ESP_SURFACE_NONE;
            destroy = surface->closing && !surface->writer_active && !surface->acquire_active;
            taskEXIT_CRITICAL(&g_surface_lock);
            pxa_raster_bindings_release(&bindings);
            if (destroy) destroy_surface(surface);
            *result = status;
            return false;
        }
        frame_id = list.frame_id;
        surface->last_frame_id = frame_id;
        ++surface->submitted_frames;
        ++surface->raster_telemetry.submitted_frames;
        if (input_timestamp_us != 0) {
            record_latency(PXA_ESP_SURFACE_LATENCY_PRESENT,
                latency_us(input_timestamp_us, queued_us),
                &g_input_metrics.sample_to_present_total_us,
                &g_input_metrics.sample_to_present_max_us,
                &g_input_metrics.sample_to_present_count);
        }
        g_next_input_timestamp_us = 0;
        taskEXIT_CRITICAL(&g_surface_lock);
    }
    started_us = (uint64_t)esp_timer_get_time();
    target.prefilled_commands =
        prefill_raster_background(draw_bytes, &list, &target);
    memset(&frame_telemetry, 0, sizeof(frame_telemetry));
    execute_raster_draw_list(draw_bytes, &list, &target, &resources,
                             &frame_telemetry, &main_us, &worker_us,
                             &split_row);
    finished_us = (uint64_t)esp_timer_get_time();
    pxa_raster_bindings_release(&bindings);
    /* The raster wrote through the cache, so push those lines out before any
     * consumer that is not this CPU reads the frame: the PPA compose and the
     * direct-scanout DMA on esp32s31-korvo-1, the panel path on the others. One
     * burst writeback per frame is far cheaper than the uncached per-pixel
     * stores it replaces, and it is what makes the cached buffer safe. */
    if (surface->buffers[buffer_index] != NULL) {
        size_t frame_bytes =
            (size_t)surface->stride_bytes * (size_t)surface->height;
        frame_bytes = (frame_bytes + PXA_ESP_SURFACE_CACHE_ALIGNMENT - 1u) &
                      ~(size_t)(PXA_ESP_SURFACE_CACHE_ALIGNMENT - 1u);
        (void)esp_cache_msync(surface->buffers[buffer_index], frame_bytes,
                              ESP_CACHE_MSYNC_FLAG_DIR_C2M);
    }

    taskENTER_CRITICAL(&g_surface_lock);
    g_materialize_active = false;
    --surface->writer_active;
    surface->raster_draw_rendering = PXA_ESP_SURFACE_NONE;
    surface->writing = PXA_ESP_SURFACE_NONE;
    if (surface->magic != PXA_ESP_SURFACE_MAGIC || surface->closing) {
        destroy = surface->magic == PXA_ESP_SURFACE_MAGIC &&
                  !surface->writer_active && !surface->acquire_active;
        taskEXIT_CRITICAL(&g_surface_lock);
        if (destroy) destroy_surface(surface);
        if (result != NULL) *result = PXA_STATUS_CANCELLED;
        return false;
    }
    if (surface->pending != PXA_ESP_SURFACE_NONE) {
        ++surface->dropped_frames;
        ++surface->replaced_frames;
        ++surface->raster_telemetry.dropped_frames;
    }
    surface->pending = (int8_t)buffer_index;
    surface->pending_frame_id = frame_id;
    surface->pending_input_timestamp_us = input_timestamp_us;
    surface->raster_buffer_ready_us[buffer_index] = finished_us;
    surface->raster_telemetry.host_raster_us += finished_us - started_us;
    surface->raster_telemetry.queue_wait_us +=
        started_us >= queued_us ? started_us - queued_us : 0;
    surface->raster_telemetry.last_host_raster_us =
        finished_us - started_us > UINT32_MAX
            ? UINT32_MAX
            : (uint32_t)(finished_us - started_us);
    surface->raster_main_us = main_us;
    surface->raster_worker_us = worker_us;
    surface->raster_split_row = split_row;
    ++surface->raster_telemetry.rendered_frames;
    surface->raster_telemetry.draw_list_bytes +=
        frame_telemetry.draw_list_bytes;
    surface->raster_telemetry.covered_pixels +=
        frame_telemetry.covered_pixels;
    surface->raster_telemetry.clear_commands +=
        frame_telemetry.clear_commands;
    surface->raster_telemetry.flat_quad_commands +=
        frame_telemetry.flat_quad_commands;
    surface->raster_telemetry.textured_quad_commands +=
        frame_telemetry.textured_quad_commands;
    surface->raster_telemetry.sprite_commands +=
        frame_telemetry.sprite_commands;
    surface->raster_telemetry.last_draw_list_bytes =
        frame_telemetry.last_draw_list_bytes;
    surface->raster_telemetry.last_covered_pixels =
        frame_telemetry.last_covered_pixels;
    if (perf_surface_matches_locked(surface)) {
        if (g_perf->info.raster_count < PXA_ESP_SURFACE_PERF_CAPACITY) {
            g_perf->raster_us[g_perf->info.raster_count++] =
                surface->raster_telemetry.last_host_raster_us;
            if (frame_telemetry.last_draw_list_bytes <
                g_perf->info.list_min_bytes)
                g_perf->info.list_min_bytes =
                    frame_telemetry.last_draw_list_bytes;
            if (frame_telemetry.last_draw_list_bytes >
                g_perf->info.list_max_bytes)
                g_perf->info.list_max_bytes =
                    frame_telemetry.last_draw_list_bytes;
            if (frame_telemetry.last_covered_pixels <
                g_perf->info.covered_min_pixels)
                g_perf->info.covered_min_pixels =
                    frame_telemetry.last_covered_pixels;
            if (frame_telemetry.last_covered_pixels >
                g_perf->info.covered_max_pixels)
                g_perf->info.covered_max_pixels =
                    frame_telemetry.last_covered_pixels;
        } else {
            ++g_perf->info.raster_overflow;
        }
    }
    if (surface->raster_telemetry.rendered_frames != 0 &&
        surface->raster_telemetry.rendered_frames % UINT64_C(120) == 0) {
        log_telemetry = 1;
        submitted_frames = surface->submitted_frames;
        rendered_frames = surface->raster_telemetry.rendered_frames;
        visible_frames = surface->raster_telemetry.visible_frames;
        dropped_frames = surface->raster_telemetry.dropped_frames;
        queue_wait_us = surface->raster_telemetry.queue_wait_us;
        present_us = surface->raster_telemetry.present_us;
        raster_us = surface->raster_telemetry.last_host_raster_us;
        draw_list_bytes = surface->raster_telemetry.last_draw_list_bytes;
        covered_pixels = surface->raster_telemetry.last_covered_pixels;
        mailbox_capacity_0 = surface->raster_draw_capacities[0];
        mailbox_capacity_1 = surface->raster_draw_capacities[1];
        main_us = surface->raster_main_us;
        worker_us = surface->raster_worker_us;
        split_row = surface->raster_split_row;
    }
    taskEXIT_CRITICAL(&g_surface_lock);
    if (log_telemetry) {
        ESP_LOGI(PXA_ESP_SURFACE_TAG,
                 "Raster: submitted=%llu rendered=%llu visible=%llu "
                 "dropped=%llu list=%uB "
                 "pixels=%u raster=%uus split=%u parts=%u/%uus "
                 "queue_avg=%lluus present_avg=%lluus "
                 "mailbox=%u/%uB",
                 (unsigned long long)submitted_frames,
                 (unsigned long long)rendered_frames,
                 (unsigned long long)visible_frames,
                 (unsigned long long)dropped_frames,
                 (unsigned)draw_list_bytes, (unsigned)covered_pixels,
                 (unsigned)raster_us, (unsigned)split_row,
                 (unsigned)main_us,
                 (unsigned)worker_us,
                 (unsigned long long)(rendered_frames != 0
                                          ? queue_wait_us / rendered_frames
                                          : 0),
                 (unsigned long long)(visible_frames != 0
                                          ? present_us / visible_frames
                                          : 0),
                 (unsigned)mailbox_capacity_0,
                 (unsigned)mailbox_capacity_1);
    }
    if (result != NULL) {
        *result = PXA_STATUS_OK;
        notify_frame_ready();
    }
    return true;
}

static bool materialize_latest_raster_draw(void) {
    return render_raster_draw(NULL, NULL, 0, NULL, false);
}

static bool acquire_latest(pxa_esp_surface_frame_t *frame, bool direct_only,
                           bool current_only, bool prepare_raster,
                           bool allow_alpha, bool allow_native) {
    pxa_esp_surface_t *surface;
    pxa_esp_surface_ui_alpha_provider_fn ui_alpha_provider;
    void *ui_alpha_provider_context;
    pxa_esp_surface_ui_alpha_provider_fn system_alpha_provider;
    void *system_alpha_provider_context;
    bool runtime_modal_active;
    bool full_ui_region;
    bool alpha_available = true;
    int release_ready = 0;
    pxa_esp_surface_frame_ready_fn resume_raster = NULL;
    void *resume_context = NULL;
    uint64_t candidate_frame_id;
    int index;
    if (frame == NULL) return false;
    memset(frame, 0, sizeof(*frame));
    if (direct_only && !allow_alpha &&
        pxa_esp_surface_composition_required()) return false;
    if (prepare_raster && !current_only) (void)materialize_latest_raster_draw();
    taskENTER_CRITICAL(&g_surface_lock);
    surface = g_surface;
    if (!g_host_visible || !g_display_unlocked || (!g_presentation_visible && !current_only) ||
        g_debug_install_hidden || surface == NULL ||
        surface->closing ||
        !surface->layer.visible ||
        g_acquired_surface != NULL ||
        surface->acquire_active ||
        (surface->current == PXA_ESP_SURFACE_NONE &&
         (surface->pending == PXA_ESP_SURFACE_NONE ||
          (current_only && g_presentation_visible)))) {
        taskEXIT_CRITICAL(&g_surface_lock);
        return false;
    }
    candidate_frame_id = surface->pending != PXA_ESP_SURFACE_NONE
                             ? surface->pending_frame_id
                             : surface->current_frame_id;
    if (direct_only &&
        (g_system_overlay_visible || g_power_overlay_visible ||
         (g_runtime_modal_count != 0 && g_system_alpha_provider == NULL) ||
         surface->opaque_ui_region_count != 0 ||
         (g_direct_resume_barrier &&
          candidate_frame_id <= g_direct_resume_after_frame_id))) {
        taskEXIT_CRITICAL(&g_surface_lock);
        return false;
    }
    if (direct_only) {
        g_direct_resume_barrier = false;
        g_direct_resume_after_frame_id = 0;
    }
    surface->acquire_new = !current_only &&
                           surface->pending != PXA_ESP_SURFACE_NONE;
    if (surface->acquire_new) {
        /* The display holds at most one lease. Once it takes the replacement,
         * the producer can fill the old front buffer during rotation or DMA.
         * A mapped producer additionally needs its reliable release event. */
        const bool async_raster = g_raster_notify != NULL &&
            (surface->flags & (PXA_ESP_SURFACE_FLAG_GAME_RENDER |
                               PXA_ESP_SURFACE_FLAG_BORROW_COMMANDS)) == PXA_ESP_SURFACE_FLAG_GAME_RENDER;
        if ((async_raster || (surface->flags & (PXA_SURFACE_FLAG_GUEST_MAPPED | PXA_SURFACE_FLAG_HOST_PRODUCED))) &&
            surface->current != PXA_ESP_SURFACE_NONE) {
            if (surface->flags & PXA_SURFACE_FLAG_GUEST_MAPPED) {
                if (!enqueue_release_locked(surface, surface->current,
                                            surface->current_frame_id)) {
                    taskEXIT_CRITICAL(&g_surface_lock);
                    return false;
                }
                release_ready = 1;
            }
            if (async_raster && surface->raster_draw_pending != PXA_ESP_SURFACE_NONE) {
                resume_raster = g_raster_notify;
                resume_context = g_raster_notify_context;
            }
            surface->current = PXA_ESP_SURFACE_NONE;
            surface->current_frame_id = 0;
            surface->current_input_timestamp_us = 0;
        }
        index = surface->pending;
        surface->pending = PXA_ESP_SURFACE_NONE;
        frame->damage_row_begin = surface->pending_damage_row_begin;
        frame->damage_row_end = surface->pending_damage_row_end;
        surface->acquired_frame_id = surface->pending_frame_id;
        surface->acquired_input_timestamp_us =
            surface->pending_input_timestamp_us;
        surface->pending_input_timestamp_us = 0;
    } else if (surface->current != PXA_ESP_SURFACE_NONE) {
        index = surface->current;
        surface->acquired_frame_id = surface->current_frame_id;
        surface->acquired_input_timestamp_us =
            surface->current_input_timestamp_us;
    } else {
        /* Recents can cover a starting app before its first scanout. Borrow
         * its pending pixels without consuming the display's submission. */
        index = surface->pending;
        surface->acquired_frame_id = surface->pending_frame_id;
    }
    surface->acquired = (int8_t)index;
    surface->acquire_active = 1;
    g_acquired_surface = surface;
    if (!++g_acquire_generation) ++g_acquire_generation;
    surface->acquire_generation = g_acquire_generation;
    frame->pixels = surface->buffers[index];
    surface_native_slot_t *slot = &surface->native[index];
    if (slot->draw) {
        if (slot->inline_payload) {
            frame->pixels = surface->readback_frame_id == surface->acquired_frame_id
                ? surface->readback : NULL;
            surface->leased_readback = frame->pixels != NULL;
        } else if (!slot->materialized) frame->pixels = NULL;
        if (allow_native) {
            frame->native_payload = native_payload(slot);
            frame->native_draw = slot->draw;
        }
    }
    frame->stride_bytes = surface->stride_bytes;
    frame->width = surface->width;
    frame->height = surface->height;
    frame->format = surface->format;
    frame->flags = surface->flags;
    frame->x = surface->layer.x;
    frame->y = surface->layer.y;
    frame->z = surface->layer.z;
    frame->visible = surface->layer.visible;
    runtime_modal_active = g_runtime_modal_count != 0;
    full_ui_region = g_system_overlay_visible || g_power_overlay_visible ||
                     (runtime_modal_active && g_system_alpha_provider == NULL);
    if (full_ui_region) {
        /* The host modal is already rendered into LVGL's framebuffer. Keep
         * that framebuffer over the app Surface for the duration of the
         * modal, then restore the app's own trusted-UI regions. */
        frame->opaque_ui_region_count = 1;
        frame->opaque_ui_regions[0].x = 0;
        frame->opaque_ui_regions[0].y = 0;
        frame->opaque_ui_regions[0].width = surface->width;
        frame->opaque_ui_regions[0].height = surface->height;
    } else {
        frame->opaque_ui_region_count = surface->opaque_ui_region_count;
    }
    frame->suppress_guest_alpha = full_ui_region;
    if (!full_ui_region && frame->opaque_ui_region_count != 0)
        memcpy(frame->opaque_ui_regions, surface->opaque_ui_regions,
               (size_t)frame->opaque_ui_region_count *
                   sizeof(frame->opaque_ui_regions[0]));
    frame->frame_id = surface->acquired_frame_id;
    frame->raster_ready_tick_us = (uint32_t)surface->raster_buffer_ready_us[index];
    frame->input_timestamp_us = surface->acquired_input_timestamp_us;
    frame->lease = surface->acquire_generation;
    ui_alpha_provider = g_ui_alpha_provider;
    ui_alpha_provider_context = g_ui_alpha_provider_context;
    system_alpha_provider = g_system_alpha_provider;
    system_alpha_provider_context = g_system_alpha_provider_context;
    taskEXIT_CRITICAL(&g_surface_lock);
    if (release_ready) notify_release_ready();
    if (resume_raster) resume_raster(resume_context);
    if (ui_alpha_provider != NULL &&
        !ui_alpha_provider(ui_alpha_provider_context, &frame->ui_alpha_plane)) {
        memset(&frame->ui_alpha_plane, 0, sizeof(frame->ui_alpha_plane));
        alpha_available = false;
    }
    if (system_alpha_provider != NULL &&
        !system_alpha_provider(system_alpha_provider_context,
                               &frame->system_alpha_plane)) {
        memset(&frame->system_alpha_plane, 0,
               sizeof(frame->system_alpha_plane));
        alpha_available = false;
    }
    if (frame->system_alpha_plane.visible &&
        (frame->system_alpha_plane.pixels == NULL ||
         frame->system_alpha_plane.alpha == NULL ||
         frame->system_alpha_plane.width == 0 ||
         frame->system_alpha_plane.height == 0) && !full_ui_region) {
        frame->opaque_ui_region_count = 1;
        frame->opaque_ui_regions[0] = (pxa_surface_damage_rect_t){
            .x = 0, .y = 0, .width = surface->width,
            .height = surface->height};
        frame->suppress_guest_alpha = 1;
    }
    if (allow_alpha && (!alpha_available || frame->opaque_ui_region_count != 0)) {
        pxa_esp_surface_release_frame(frame->lease);
        memset(frame, 0, sizeof(*frame));
        return false;
    }
    if (!allow_native && !frame->pixels && !pxa_esp_surface_materialize_frame(frame)) {
        pxa_esp_surface_release_frame(frame->lease);
        memset(frame, 0, sizeof(*frame));
        return false;
    }
    return true;
}

bool pxa_esp_surface_materialize_frame(pxa_esp_surface_frame_t *frame) {
    if (!frame || !frame->lease) return false;
    taskENTER_CRITICAL(&g_surface_lock);
    pxa_esp_surface_t *surface = g_acquired_surface;
    if (!surface || frame->lease != surface->acquire_generation ||
        frame->frame_id != surface->acquired_frame_id) {
        taskEXIT_CRITICAL(&g_surface_lock);
        return false;
    }
    const int index = surface->acquired;
    taskEXIT_CRITICAL(&g_surface_lock);
    /* Only the owner of this exclusive read lease may draw or release it. */
    surface_native_slot_t *slot = &surface->native[index];
    if (!materialize_read_lease(surface, index)) return false;
    frame->pixels = slot->inline_payload ? surface->readback : surface->buffers[index];
    return true;
}

bool pxa_esp_surface_acquire_latest_native_for_direct(pxa_esp_surface_frame_t *frame) {
    return acquire_latest(frame, true, false, true, false, true);
}

bool pxa_esp_surface_acquire_latest_for_composition(pxa_esp_surface_frame_t *frame) {
    return acquire_latest(frame, false, false, true, false, true);
}

bool pxa_esp_surface_acquire_latest(pxa_esp_surface_frame_t *frame) {
    return acquire_latest(frame, false, false, true, false, false);
}

bool pxa_esp_surface_acquire_current_for_preview(
    pxa_esp_surface_frame_t *frame) {
    if (acquire_latest(frame, false, true, false, false, false)) return true;
    /* A queued game may start behind Recents. Produce just its first frame
     * on demand, leaving it pending and keeping presentation suspended. */
    return frame != NULL && render_raster_draw(NULL, NULL, 0, NULL, true) &&
           acquire_latest(frame, false, true, false, false, false);
}

bool pxa_esp_surface_acquire_latest_for_direct(
    pxa_esp_surface_frame_t *frame) {
    return acquire_latest(frame, true, false, true, false, false);
}

bool pxa_esp_surface_prepare_latest_raster(void) {
    return materialize_latest_raster_draw();
}

bool pxa_esp_surface_has_pending_raster_draw(void) {
    bool pending;
    taskENTER_CRITICAL(&g_surface_lock);
    pending = g_surface != NULL && !g_surface->closing &&
              g_surface->raster_draw_pending != PXA_ESP_SURFACE_NONE;
    taskEXIT_CRITICAL(&g_surface_lock);
    return pending;
}

bool pxa_esp_surface_acquire_prepared(pxa_esp_surface_frame_t *frame,
                                      bool direct_only) {
    return acquire_latest(frame, direct_only, false, false, false, false);
}

bool pxa_esp_surface_acquire_prepared_with_alpha(pxa_esp_surface_frame_t *frame) {
    return acquire_latest(frame, true, false, false, true, false);
}

bool pxa_esp_surface_acquire_prepared_native(pxa_esp_surface_frame_t *frame) {
    return acquire_latest(frame, true, false, false, true, true);
}

bool pxa_esp_surface_has_visible_surface(void) {
    bool visible;
    taskENTER_CRITICAL(&g_surface_lock);
    visible = g_host_visible && g_display_unlocked && g_presentation_visible && !g_debug_install_hidden && g_surface != NULL &&
              !g_surface->closing && g_surface->layer.visible;
    taskEXIT_CRITICAL(&g_surface_lock);
    return visible;
}

bool pxa_esp_surface_has_pending_frame(void) {
    bool pending;
    taskENTER_CRITICAL(&g_surface_lock);
    pending = g_host_visible && g_display_unlocked && g_presentation_visible && !g_debug_install_hidden && g_surface != NULL &&
              !g_surface->closing &&
              g_surface->layer.visible &&
              (g_surface->pending != PXA_ESP_SURFACE_NONE ||
               g_surface->raster_draw_pending != PXA_ESP_SURFACE_NONE);
    taskEXIT_CRITICAL(&g_surface_lock);
    return pending;
}

bool pxa_esp_surface_get_present_info(
    pxa_esp_surface_present_info_t *info) {
    pxa_esp_surface_t *surface;
    if (info == NULL) return false;
    taskENTER_CRITICAL(&g_surface_lock);
    surface = g_surface;
    if (surface == NULL || surface->closing ||
        surface->magic != PXA_ESP_SURFACE_MAGIC) {
        taskEXIT_CRITICAL(&g_surface_lock);
        return false;
    }
    info->width = surface->width;
    info->height = surface->height;
    info->x = surface->layer.x;
    info->y = surface->layer.y;
    info->format = surface->format;
    info->host_produced = (surface->flags & PXA_SURFACE_FLAG_HOST_PRODUCED) != 0;
    info->unobstructed = !surface->opaque_ui_region_count && !g_system_overlay_visible &&
                         !g_power_overlay_visible && !g_runtime_modal_count;
    info->visible = surface->layer.visible && g_host_visible &&
                    g_display_unlocked && g_presentation_visible && !g_debug_install_hidden;
    info->raster_pending = (surface->flags & PXA_ESP_SURFACE_FLAG_GAME_RENDER) != 0 &&
                           (surface->raster_draw_pending != PXA_ESP_SURFACE_NONE ||
                            surface->raster_draw_rendering != PXA_ESP_SURFACE_NONE ||
                            surface->pending != PXA_ESP_SURFACE_NONE);
    taskEXIT_CRITICAL(&g_surface_lock);
    return true;
}

void pxa_esp_surface_release_frame(uint64_t lease) {
    pxa_esp_surface_t *surface;
    uint8_t *unused_readback = NULL;
    uint32_t generation =
        lease <= UINT32_MAX ? (uint32_t)lease : UINT32_C(0);
    int destroy = 0;
    if (generation == 0) return;
    taskENTER_CRITICAL(&g_surface_lock);
    surface = g_acquired_surface;
    if (surface == NULL) {
        taskEXIT_CRITICAL(&g_surface_lock);
        return;
    }
    if (surface->magic != PXA_ESP_SURFACE_MAGIC ||
        !surface->acquire_active ||
        surface->acquire_generation != generation) {
        taskEXIT_CRITICAL(&g_surface_lock);
        return;
    }
    if (surface->acquire_new) {
        surface->current = surface->acquired;
        surface->current_frame_id = surface->acquired_frame_id;
        surface->current_input_timestamp_us =
            surface->acquired_input_timestamp_us;
        ++surface->presented_frames;
        if ((surface->flags & PXA_ESP_SURFACE_FLAG_GAME_RENDER) != 0)
            ++surface->raster_telemetry.visible_frames;
    }
    if (surface->readback) {
        if (surface->leased_readback) {
            surface->direct_uses = 0;
        } else if (++surface->direct_uses >= 2) {
            unused_readback = surface->readback;
            surface->readback = NULL;
            surface->readback_frame_id = 0;
            surface->direct_uses = 0;
        }
        surface->leased_readback = false;
    }
    surface->acquired = PXA_ESP_SURFACE_NONE;
    surface->acquire_active = 0;
    surface->acquire_new = 0;
    surface->acquired_frame_id = 0;
    surface->acquired_input_timestamp_us = 0;
    g_acquired_surface = NULL;
    if (surface->closing && !surface->writer_active) destroy = 1;
    taskEXIT_CRITICAL(&g_surface_lock);
    if (unused_readback) surface_native_release(PXA_SURFACE_NATIVE_FRAME, unused_readback);
    if (destroy) destroy_surface(surface);
}

#else

size_t pxa_esp_surface_staging_capacity(const uint8_t *pixels, size_t bytes) {
    (void)pixels; (void)bytes; return 0;
}
bool pxa_esp_surface_stage_native(uint8_t *staging_rgb, size_t bytes,
                                  pxa_esp_surface_native_draw_fn draw, void **payload) {
    (void)staging_rgb; (void)bytes; (void)draw;
    if (payload) *payload = NULL;
    return false;
}
bool pxa_esp_surface_stage_native_reference(uint8_t *staging_rgb, size_t bytes,
    pxa_esp_surface_native_draw_fn draw, const void *reference,
    pxa_esp_surface_native_release_fn release, void **payload) {
    (void)reference; (void)release;
    return pxa_esp_surface_stage_native(staging_rgb, bytes, draw, payload);
}
void pxa_esp_surface_cancel_native(uint8_t *staging_rgb) { (void)staging_rgb; }
bool pxa_esp_surface_acquire_latest_native_for_direct(pxa_esp_surface_frame_t *frame) {
    (void)frame; return false;
}
bool pxa_esp_surface_acquire_latest_for_composition(pxa_esp_surface_frame_t *frame) {
    (void)frame; return false;
}
bool pxa_esp_surface_acquire_prepared_native(pxa_esp_surface_frame_t *frame) {
    (void)frame; return false;
}
bool pxa_esp_surface_materialize_frame(pxa_esp_surface_frame_t *frame) {
    (void)frame; return false;
}

void pxa_esp_surface_backend(pxa_surface_backend_t *backend) {
    if (backend != NULL) backend->struct_size = 0;
}
pxa_status_t pxa_esp_game_render_execute_compute(void *context,
    const pxa_raster_compute_t *batch) {
    (void)context; (void)batch;
    pxa_raster_compute_execute_range(batch, 0, batch->target_bytes);
    return PXA_STATUS_OK;
}
void pxa_esp_game_render_backend(pxa_game_render_backend_t *backend) {
    if (backend != NULL) backend->struct_size = 0;
}
bool pxa_esp_game_render_set_scale_profile(uint8_t supported_scale_mask,
                                           uint8_t default_scale) {
    (void)supported_scale_mask;
    (void)default_scale;
    return false;
}
void pxa_esp_game_render_get_scale_profile(
    pxa_game_render_target_profile_t *profile) {
    if (profile != NULL)
        *profile = (pxa_game_render_target_profile_t){0};
}
void pxa_esp_surface_set_frame_ready_callback(
    pxa_esp_surface_frame_ready_fn callback, void *context) {
    (void)callback;
    (void)context;
}
void pxa_esp_surface_set_raster_ready_callback(
    pxa_esp_surface_frame_ready_fn callback, void *context) {
    (void)callback;
    (void)context;
}
void pxa_esp_surface_set_release_ready_callback(
    pxa_esp_surface_frame_ready_fn callback, void *context) {
    (void)callback;
    (void)context;
}
void pxa_esp_surface_set_ui_alpha_provider(
    pxa_esp_surface_ui_alpha_provider_fn callback, void *context) {
    (void)callback;
    (void)context;
}
void pxa_esp_surface_set_system_alpha_provider(
    pxa_esp_surface_ui_alpha_provider_fn callback, void *context) {
    (void)callback;
    (void)context;
}
void pxa_esp_surface_set_fill_bands_callback(
    pxa_esp_surface_fill_bands_fn callback, void *context) {
    (void)callback;
    (void)context;
}
void pxa_esp_surface_require_composition(void) {}
bool pxa_esp_surface_composition_required(void) { return false; }
void pxa_esp_surface_set_system_overlay_visible(bool visible) {
    (void)visible;
}
void pxa_esp_surface_set_power_overlay_visible(bool visible) {
    (void)visible;
}
void pxa_esp_surface_runtime_modal_enter(void) {}
void pxa_esp_surface_runtime_modal_leave(void) {}
void pxa_esp_surface_set_host_visible(bool visible) { (void)visible; }
void pxa_esp_surface_set_presentation_visible(bool visible) { (void)visible; }
void pxa_esp_surface_set_debug_install_visible(bool visible) { (void)visible; }
void pxa_esp_surface_set_display_unlocked(bool unlocked) {
    (void)unlocked;
}
bool pxa_esp_surface_try_resume_direct_scanout(uint64_t frame_id) {
    (void)frame_id;
    return false;
}
void pxa_esp_surface_note_input_sample(uint64_t timestamp_us) {
    (void)timestamp_us;
}
void pxa_esp_surface_note_input_delivered(uint64_t timestamp_us,
                                          uint64_t delivered_us) {
    (void)timestamp_us;
    (void)delivered_us;
}
void pxa_esp_surface_note_pointer_delivered(uint64_t timestamp_us,
                                            uint64_t delivered_us) {
    (void)timestamp_us;
    (void)delivered_us;
}
void pxa_esp_surface_note_frame_presented(uint64_t timestamp_us,
                                          uint64_t presented_us) {
    (void)timestamp_us;
    (void)presented_us;
}
void pxa_esp_surface_note_game_frame_presented(uint64_t frame_id,
                                                uint64_t presented_us) {
    (void)frame_id;
    (void)presented_us;
}
void pxa_esp_surface_take_input_metrics(
    pxa_esp_surface_input_metrics_t *metrics) {
    if (metrics != NULL) *metrics = (pxa_esp_surface_input_metrics_t){0};
}
void pxa_esp_surface_take_display_input_metrics(
    pxa_esp_surface_input_metrics_t *metrics) {
    pxa_esp_surface_take_input_metrics(metrics);
}
void pxa_esp_surface_memory_snapshot(pxa_esp_surface_memory_info_t *info) {
    if (info != NULL) *info = (pxa_esp_surface_memory_info_t){0};
}
bool pxa_esp_surface_perf_start(void) { return false; }
bool pxa_esp_surface_perf_start_display(void) { return false; }
void pxa_esp_surface_note_panel_presented(uint64_t frame_id, uint64_t input_timestamp_us,
                                          uint32_t raster_ready_tick_us, uint64_t presented_us) {
    (void)frame_id;
    (void)input_timestamp_us;
    (void)raster_ready_tick_us;
    (void)presented_us;
}
void pxa_esp_surface_note_display_frame_presented(uint64_t presented_us) {
    (void)presented_us;
}
bool pxa_esp_surface_perf_stop(pxa_esp_surface_perf_info_t *info) {
    (void)info;
    return false;
}
bool pxa_esp_surface_perf_read(pxa_esp_surface_perf_kind_t kind,
                               uint32_t offset, uint32_t *values,
                               uint32_t capacity, uint32_t *count) {
    (void)kind;
    (void)offset;
    (void)values;
    (void)capacity;
    (void)count;
    return false;
}
void pxa_esp_surface_perf_clear(void) {}
bool pxa_esp_surface_acquire_latest(pxa_esp_surface_frame_t *frame) {
    (void)frame;
    return false;
}
bool pxa_esp_surface_acquire_current_for_preview(
    pxa_esp_surface_frame_t *frame) {
    (void)frame;
    return false;
}
bool pxa_esp_surface_acquire_latest_for_direct(
    pxa_esp_surface_frame_t *frame) {
    (void)frame;
    return false;
}
bool pxa_esp_surface_prepare_latest_raster(void) { return false; }
bool pxa_esp_surface_has_pending_raster_draw(void) { return false; }
bool pxa_esp_surface_acquire_prepared(pxa_esp_surface_frame_t *frame,
                                      bool direct_only) {
    (void)frame;
    (void)direct_only;
    return false;
}
bool pxa_esp_surface_acquire_prepared_with_alpha(pxa_esp_surface_frame_t *frame) {
    (void)frame;
    return false;
}
bool pxa_esp_surface_has_pending_frame(void) { return false; }
bool pxa_esp_surface_has_visible_surface(void) { return false; }
bool pxa_esp_surface_get_present_info(
    pxa_esp_surface_present_info_t *info) {
    (void)info;
    return false;
}
void pxa_esp_surface_release_frame(uint64_t lease) { (void)lease; }

void pxa_esp_surface_note_raster_frame_presented(uint64_t frame_id,
                                                 uint64_t input_timestamp_us,
                                                 uint64_t presented_us,
                                                 uint32_t elapsed_us) {
    (void)frame_id;
    (void)input_timestamp_us;
    (void)presented_us;
    (void)elapsed_us;
}

#endif

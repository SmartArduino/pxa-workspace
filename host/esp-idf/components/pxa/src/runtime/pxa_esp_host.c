/* ESP32 runtime host on the C stack. Implements the public host entry points
 * (boot, launch, back, manage) entirely on libpxa: the C WAMR engine
 * adapter, the C services with ESP backends (LittleFS permission policy,
 * LittleFS private data via the posix adapters), esp_timer clock and
 * watchdog, and the FreeRTOS command queue with a dedicated runtime
 * thread. Replaces the legacy C++ runtime host. */

#include "pxa_esp_host.h"
#include "pxa_esp_ime.h"

#if defined(ESP_PLATFORM)
#include "sdkconfig.h"

#ifdef CONFIG_PXA_NATIVE_EMULATOR_PROBE
#include "pxa_esp_native_emulator.h"
#include "pxa_native_emulator.h"
#define PXA_NATIVE_EMULATOR_SERVICE_COUNT 1
#else
#define PXA_NATIVE_EMULATOR_SERVICE_COUNT 0
#endif

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "esp_heap_caps.h"
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_memory_utils.h"
#include "esp_pthread.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lvgl.h"
#if LV_USE_OS == LV_OS_FREERTOS
#include "src/core/lv_global.h"
#endif

#include "pxa/activation.h"
#include "pxa/assets.h"
#include "pxa/audio.h"
#include "pxa/clock.h"
#include "pxa/posix/pxa_posix_clock.h"
#include "pxa/fs.h"
#include "pxa/surface.h"
#include "pxa/ipc.h"
#include "pxa/lease.h"
#include "pxa/lvgl/pxa_lvgl_ui.h"
#include "pxa/lvgl/pxa_lvgl_dialog_style.h"
#include "pxa/net.h"
#include "pxa/package.h"
#include "pxa/permission.h"
#include "pxa/runtime.h"
#include "pxa/scheduler.h"
#include "pxa/sensor.h"
#include "pxa/storage.h"
#include "pxa/ui.h"
#include "pxa/wamr/pxa_wamr_engine.h"
#include "pxa/wasi.h"
#include "pxa/window.h"
#include "pxa_host_window_metrics.h"
#include "pxa/pxa_port.h"
#include "pxa/wire.h"
#include "pxa_esp_package_store.h"
#include "pxa_esp_card_apps.h"
#include "pxa_esp_store_download.h"
#include "pxa_esp_store_cache.h"
#include "pxa_esp_permission_store.h"
#include "pxa_esp_services.h"
#include "pxa_esp_resource_memory.h"
#include "pxa_esp_ui_shell.h"
#include "pxa_esp_install_capacity.h"
#include "pxa_esp_audio.h"
#include "pxa/pxa_esp_surface.h"
#include "pxa_esp_net.h"
#include "pxa_esp_ui_assets.h"
#include "pxa_host_activation_arena.h"
#include "pxa_host_clock_slots.h"
#include "pxa_host_command.h"
#include "pxa_host_maintenance.h"
#include "pxa_host_ui_event_text.h"
#include "pxa_host_pointer_mailbox.h"
#include "pxa_host_controller_state.h"
#include "pxa_host_main_loop.h"
#include "pxa/event_port.h"
#include "pxa/file_view.h"
#include "pxa_esp_store_policy.h"
#include "pxa_package_identity_match.h"
#include "pxa/pxa_esp_system_font.h"
#include "pxa/pxa_esp_font_source.h"

#define PXA_ESP_HOST_TAG "PxaHost"
#define PXA_ESP_HOST_MAX_APP_ID PXA_HOST_COMMAND_MAX_IDENTITY_BYTES
#define PXA_ESP_HOST_MAX_PATH 160
#define PXA_ESP_HOST_MAX_SERVICES (23 + PXA_GUEST_BLUETOOTH + PXA_VOICE_TRIGGER_SERVICE_COUNT + \
    PXA_PERIPHERALS_SERVICE_COUNT + PXA_NATIVE_EMULATOR_SERVICE_COUNT)
#if PXA_ENABLE_PERIPHERALS
#define PXA_PERIPHERALS_SERVICE_COUNT 1
#else
#define PXA_PERIPHERALS_SERVICE_COUNT 0
#endif
#if PXA_ENABLE_VOICE_TRIGGER
#define PXA_VOICE_TRIGGER_SERVICE_COUNT 1
#else
#define PXA_VOICE_TRIGGER_SERVICE_COUNT 0
#endif
#define PXA_ESP_HOST_EVENT_DRAIN_ROUNDS 3
#define PXA_ESP_HOST_BACK_EVENT_DRAIN_LIMIT 32
#define PXA_ESP_HOST_POINTER_MOVE_MIN_INTERVAL_US 16000
#define PXA_ESP_HOST_MAINTENANCE_PERIOD_US 1000000
#define PXA_ESP_HOST_LIFECYCLE_PERIOD_US 100000
#define PXA_ESP_HOST_WORK_CANCEL_GRACE_MS UINT64_C(500)
#define PXA_ESP_HOST_UI_DYNAMIC_BYTES (512 * 1024)
#define PXA_ESP_HOST_UI_TRANSACTION_BYTES (192 * 1024)
#define PXA_ESP_HOST_UI_CANVAS_BYTES (128 * 1024)
#define PXA_ESP_WAMR_ALLOC_ALIGNMENT 8u

#define PXA_CORE_SERVICE_ID UINT16_C(1)
#define PXA_CONFIG_SERVICE_VERSION UINT16_C(4)
#define PXA_SYSTEM_CONFIG_ENVIRONMENT UINT16_C(12)
#define PXA_SYSTEM_CONFIGURATION_LOCALE UINT16_C(1)
#define PXA_SYSTEM_CONFIGURATION_TEXT_DIRECTION UINT16_C(0x8002)
#define PXA_SYSTEM_LOCALE_MAX_BYTES 63u
#ifndef CONFIG_PXA_GUEST_STACK_SIZE
#define CONFIG_PXA_GUEST_STACK_SIZE (128 * 1024)
#endif
#ifndef CONFIG_PXA_HOST_MANAGED_HEAP_SIZE
#define CONFIG_PXA_HOST_MANAGED_HEAP_SIZE (16 * 1024)
#endif
#ifndef CONFIG_PXA_CALL_TIMEOUT_MS
#define CONFIG_PXA_CALL_TIMEOUT_MS 30000
#endif
#ifndef CONFIG_PXA_WATCHDOG_PERIOD_MS
#define CONFIG_PXA_WATCHDOG_PERIOD_MS 2000
#endif
#define PXA_ESP_HOST_WATCHDOG_PERIOD_US \
    ((uint64_t)CONFIG_PXA_WATCHDOG_PERIOD_MS * UINT64_C(1000))
#ifndef PXA_ESP_ACCEPTANCE_PERF
#define PXA_ESP_ACCEPTANCE_PERF 0
#endif
#ifndef CONFIG_PXA_COMMAND_QUEUE_LENGTH
#define CONFIG_PXA_COMMAND_QUEUE_LENGTH 16
#endif
/* The runtime stack has to live in internal RAM (flash operations run on it).
 * A board can be without a contiguous block of that size while its own
 * bring-up and the PXADB tasks settle - SenseCAP Watcher first reports an
 * 11 KiB largest block where the stack needs 12 KiB, and a 17 KiB block a
 * little later - so a failed attempt is retried from a timer instead of
 * blocking the boot path or moving the stack out of internal RAM. */
#define PXA_ESP_HOST_RUNTIME_RETRY_MS 1500
#define PXA_ESP_HOST_RUNTIME_RETRY_ATTEMPTS 20
#ifndef CONFIG_PXA_RUNTIME_TASK_STACK_SIZE
#define CONFIG_PXA_RUNTIME_TASK_STACK_SIZE (12 * 1024)
#endif
#define PXA_ESP_HOST_MIN_AOT_TASK_STACK_SIZE (12 * 1024)
#ifndef CONFIG_PXA_RUNTIME_TASK_PRIORITY
#define CONFIG_PXA_RUNTIME_TASK_PRIORITY 4
#endif
#ifndef CONFIG_PXA_RUNTIME_TASK_AFFINITY
#define CONFIG_PXA_RUNTIME_TASK_AFFINITY tskNO_AFFINITY
#endif

#if defined(CONFIG_IDF_TARGET_ESP32S31)
#define PXA_ESP_HOST_TARGET "esp32-s31"
#elif defined(CONFIG_IDF_TARGET_ESP32P4)
#define PXA_ESP_HOST_TARGET "esp32-p4"
#elif defined(CONFIG_IDF_TARGET_ESP32S3)
#define PXA_ESP_HOST_TARGET "esp32-s3"
#else
#error "PXA ESP host target is not defined for this IDF target"
#endif

/* The public permission projection owns one text buffer per field. */
typedef char pxa_esp_host_permission_text_must_fit[
    PXA_ESP_PACKAGE_PERMISSION_TEXT_BYTES <= PXA_HOST_PERMISSION_TEXT_MAX ? 1
                                                                          : -1];

static size_t runtime_task_stack_size(void) {
    size_t configured = CONFIG_PXA_RUNTIME_TASK_STACK_SIZE;

    /* Retain a small margin over the historical 10 KiB allocation while
     * keeping old sdkconfig files operational. */
    return configured < PXA_ESP_HOST_MIN_AOT_TASK_STACK_SIZE
               ? PXA_ESP_HOST_MIN_AOT_TASK_STACK_SIZE
               : configured;
}

typedef struct {
    pxa_request_token_t request_token;
    uint32_t prompt_id;
    pxa_component_t component;
} pxa_esp_host_permission_prompt_t;

typedef struct {
    char identity[PXA_ESP_HOST_MAX_APP_ID];
    char name[PXA_HOST_PACKAGE_NAME_MAX];
    uint64_t main_instance_id;
    uint16_t permission_count;
    uint8_t package_active;
    uint8_t main_active;
    uint8_t volume_key_capture_active;
    uint8_t controller_input_active;
} pxa_esp_host_public_state_t;

typedef struct {
    pxa_runtime_t *runtime;
    pxa_component_t ui_component;

    pxa_activation_coordinator_t *coordinator;
    void *coordinator_workspace;
    void *plan_workspace;

    pxa_esp_services_t services;
    pxa_esp_app_storage_t *app_storage;
    void *manifest_workspace_keep;
    uint8_t *encoded_keep;
    pxa_package_manifest_t *active_manifest;
    pxa_host_activation_arena_t activation_memory;
    char active_package_root[PXA_ESP_HOST_MAX_PATH];

    char active_identity[PXA_ESP_HOST_MAX_APP_ID];
    char active_name[PXA_HOST_PACKAGE_NAME_MAX];
    pxa_component_t active_component;
    uint64_t active_instance_id;
    uint64_t package_instance_id;
    pxa_component_t *active_components;
    size_t active_component_count;
    size_t active_component_capacity;
    pxa_esp_host_permission_prompt_t permission_prompt;

    pxa_component_t *active_jobs;
    uint64_t *job_stop_at_ms;
    uint64_t *job_force_stop_at_ms;
    pxa_scheduler_entry_t *active_work;
    pxa_work_result_t *work_result;
    int16_t activating_job_slot;
} pxa_esp_host_activation_t;

typedef struct {
    uint32_t next_permission_prompt_id;
    uint8_t initialized;
    uint8_t runtime_started;
    uint8_t runtime_starting;
    uint8_t ime_only_runtime;
    uint8_t cooperative_active;
    uint8_t cooperative_exit_pending;
    pxa_stop_reason_t cooperative_exit_reason;
    uint64_t cooperative_idle_at;
    QueueHandle_t queue;
    TaskHandle_t runtime_task;
    esp_timer_handle_t clock_timer;
    esp_timer_handle_t maintenance_timer;
    esp_timer_handle_t watchdog_timer;
    pthread_t thread;

    void *runtime_workspace;
    pxa_wamr_engine_t *engine;
    void *engine_workspace;
    pxa_component_engine_t engine_ops;
    pxa_lvgl_ui_t *ui_adapter;
    void *ui_adapter_workspace;
    pxa_ui_backend_t ui_backend;
    lv_font_t *ui_body_font;
    pxa_esp_font_source_t *ui_font_source;
    lv_font_t *ui_title_font;
    lv_font_t *ui_caption_font;
    lv_font_t *ui_label_font;
    lv_font_t *ui_headline_font;
    lv_font_t *ui_display_font;
    pxa_lvgl_ui_theme_t ui_theme;
    uint32_t ui_theme_generation;
    uint16_t ui_spacing_px;
    uint16_t ui_radius_px;
    uint32_t pending_ui_palette[PXA_UI_THEME_ROLE_COUNT];
    uint8_t ui_palette_pending;

    uint64_t last_clock_us;
    uint64_t next_maintenance_us;
    uint8_t maintenance_pending; /* queued maintenance + scheduler, same byte */
    uint8_t watchdog_enabled; /* guarded by g_wamr_watchdog_lock */
    uint8_t watchdog_in_flight; /* guarded by g_wamr_watchdog_lock */
    uint8_t ui_foreground_requested; /* guarded by g_process_state_lock */
    uint8_t display_interactive;     /* guarded by g_process_state_lock */
    uint8_t shutdown_complete;       /* guarded by g_process_state_lock */
    uint8_t lifecycle_effective;     /* runtime task only */
    uint8_t window_orientation_foreground; /* runtime task only */
    uint8_t window_orientation_restore_pending;
    uint8_t lifecycle_delivered;     /* 2 means not yet delivered */
    uint64_t shutdown_deadline_us;   /* runtime task only */
    uint8_t graceful_stop_active;    /* runtime task only */
    uint8_t graceful_stop_after_back;
    pxa_stop_reason_t graceful_stop_reason;
    char deferred_launch_identity[PXA_ESP_HOST_MAX_APP_ID];
    pxa_ui_color_scheme_t color_scheme;
    pxa_ui_color_scheme_t pending_color_scheme;
    uint8_t color_scheme_pending;
    char locale[PXA_SYSTEM_LOCALE_MAX_BYTES + 1u];
    uint8_t locale_size;
    uint8_t text_direction;
    pxa_window_insets_t pending_safe_insets;
    pxa_window_insets_t pending_system_bar_insets;
    uint8_t window_insets_pending;
    pxa_window_insets_t safe_insets;
    pxa_window_insets_t system_bar_insets;
    uint8_t window_insets_valid;
    uint32_t display_shape;
    uint32_t corner_radii[4];
    uint64_t work_epoch;
    uint64_t last_instance_id;
    uint32_t next_unresponsive_prompt_id;
    uint32_t unresponsive_prompt_id;
    pxa_host_clock_slots_t clock_slots;
    pxa_host_pointer_mailbox_t pointer_mailbox;
    pxa_host_controller_state_t controller_state;
    uint32_t controller_axes_generation;
    uint64_t controller_axes_instance;
    uint8_t controller_axes[12];
    pxa_esp_host_public_state_t public_state;
    pxa_esp_host_activation_t activation;
    pxa_esp_app_storage_t *retired_storage;
} pxa_esp_host_t;

static pxa_esp_host_t g_host;
static int32_t g_canvas_covered_top;
static void cooperative_exit(pxa_stop_reason_t reason) {
    if (!g_host.cooperative_exit_pending) g_host.cooperative_exit_reason = reason;
    g_host.cooperative_exit_pending = 1;
}
static pxa_esp_store_job_t *g_store_install;
static struct {
    uint32_t prompt_id;
    uint32_t component;
    pxa_request_token_t request_token;
    uint64_t instance_id;
    char identity[PXA_ESP_PACKAGE_ID_BYTES];
    char name[PXA_ESP_PACKAGE_NAME_BYTES];
} g_store_uninstall;
static struct {
    uint32_t prompt_id;
    char identity[PXA_ESP_PACKAGE_ID_BYTES];
} g_store_result;

static void copy_utf8_c_string(char *output, size_t capacity,
                               const char *value);

static void show_store_result(bool is_uninstall, const char *name,
                              const char *identity) {
    pxa_esp_ui_store_result_t result = {0};
    if (g_store_result.prompt_id != 0) {
        pxa_esp_ui_shell_dismiss_store_result(g_store_result.prompt_id);
        pxa_esp_surface_runtime_modal_leave();
        memset(&g_store_result, 0, sizeof(g_store_result));
    }
    result.prompt_id = ++g_host.next_permission_prompt_id;
    if (result.prompt_id == 0)
        result.prompt_id = ++g_host.next_permission_prompt_id;
    result.is_uninstall = is_uninstall ? 1u : 0u;
    copy_utf8_c_string(result.app_name, sizeof(result.app_name), name);
    g_store_result.prompt_id = result.prompt_id;
    if (!is_uninstall)
        snprintf(g_store_result.identity, sizeof(g_store_result.identity),
                 "%s", identity);
    pxa_esp_surface_runtime_modal_enter();
    if (!pxa_esp_ui_shell_post_store_result(&result)) {
        pxa_esp_surface_runtime_modal_leave();
        memset(&g_store_result, 0, sizeof(g_store_result));
    }
}
/* Discovery cache only; durable download descriptors live on their own volume. */
EXT_RAM_BSS_ATTR static pxa_esp_store_download_entry_t g_store_downloads[PXA_ESP_STORE_DOWNLOAD_SLOTS];
static pxa_host_runtime_event_fn g_runtime_event_callback;
static void *g_runtime_event_context;
static portMUX_TYPE g_runtime_event_lock = portMUX_INITIALIZER_UNLOCKED;
static pxa_host_system_request_fn g_system_request_callback;
static void *g_system_request_context;
static portMUX_TYPE g_system_request_lock = portMUX_INITIALIZER_UNLOCKED;
static pxa_host_window_changed_fn g_window_changed_callback;
static void *g_window_changed_context;
static portMUX_TYPE g_window_changed_lock = portMUX_INITIALIZER_UNLOCKED;

static pxa_lvgl_dialog_fonts_t g_dialog_fonts;

void pxa_host_set_dialog_fonts(const lv_font_t *body, const lv_font_t *label,
                               const lv_font_t *caption, const lv_font_t *title) {
    g_dialog_fonts = (pxa_lvgl_dialog_fonts_t){.body=body, .label=label, .caption=caption, .title=title};
}

const lv_font_t *pxa_esp_host_ui_body_font(void) {
    return g_dialog_fonts.body ? g_dialog_fonts.body : g_host.ui_body_font;
}

const lv_font_t *pxa_esp_host_ui_label_font(void) {
    return g_dialog_fonts.label ? g_dialog_fonts.label : g_host.ui_label_font;
}

const lv_font_t *pxa_esp_host_ui_caption_font(void) {
    return g_dialog_fonts.caption ? g_dialog_fonts.caption : g_host.ui_caption_font;
}

const lv_font_t *pxa_esp_host_ui_title_font(void) {
    return g_dialog_fonts.title ? g_dialog_fonts.title : g_host.ui_title_font;
}

uint32_t pxa_esp_host_ui_color(uint8_t index) {
    return index < PXA_UI_THEME_ROLE_COUNT ?
           g_host.ui_theme.rgba[index] : 0u;
}

const char *pxa_esp_host_ui_font_path(void) {
    return pxa_esp_font_source_path(g_host.ui_font_source);
}
static lv_font_t *load_ui_font(uint16_t size,
                                const lv_font_t *symbol_fallback) {
#if defined(CONFIG_LV_USE_FREETYPE) && CONFIG_LV_USE_FREETYPE
    /* Semantic font sizes are sp, just like the simulator. Layout dp is
     * scaled separately by the adapter; passing raw sp here made text tiny
     * on high-density panels. Reuse the existing six font objects/cache. */
    lv_lock();
    lv_display_t *display = lv_display_get_default();
    uint32_t dpi = display != NULL ? lv_display_get_dpi(display) : 160u;
    uint32_t pixels = ((uint32_t)size * (dpi != 0 ? dpi : 160u) + 80u) / 160u;
    if (pixels < 1u) pixels = 1u;
    if (pixels > 256u) pixels = 256u;
    const char *path=pxa_esp_host_ui_font_path();
    lv_font_t *font = path?lv_freetype_font_create(
        path, LV_FREETYPE_FONT_RENDER_MODE_BITMAP,
        pixels, LV_FREETYPE_FONT_STYLE_NORMAL):NULL;
    /* FreeType faces and LVGL's font caches are shared with the already
     * running boot screen. Keep creation and publication in the same lock. */
    if (font != NULL) font->fallback = symbol_fallback;
    lv_unlock();
    if (font != NULL) {
        ESP_LOGI(PXA_ESP_HOST_TAG, "UI font: %u sp -> %u px (dpi=%u, line=%u)",
                 (unsigned)size, (unsigned)pixels, (unsigned)dpi,
                 (unsigned)font->line_height);
    } else {
        ESP_LOGW(PXA_ESP_HOST_TAG, "UI font unavailable: %u sp -> %u px (dpi=%u)",
                 (unsigned)size, (unsigned)pixels, (unsigned)dpi);
    }
    return font;
#else
    (void)size;
    (void)symbol_fallback;
    return NULL;
#endif
}

static void release_ui_fonts(void) {
#if defined(CONFIG_LV_USE_FREETYPE) && CONFIG_LV_USE_FREETYPE
    lv_lock();
    if (g_host.ui_display_font != NULL)
        lv_freetype_font_delete(g_host.ui_display_font);
    if (g_host.ui_headline_font != NULL)
        lv_freetype_font_delete(g_host.ui_headline_font);
    if (g_host.ui_title_font != NULL)
        lv_freetype_font_delete(g_host.ui_title_font);
    if (g_host.ui_body_font != NULL)
        lv_freetype_font_delete(g_host.ui_body_font);
    if (g_host.ui_label_font != NULL)
        lv_freetype_font_delete(g_host.ui_label_font);
    if (g_host.ui_caption_font != NULL)
        lv_freetype_font_delete(g_host.ui_caption_font);
#endif
    g_host.ui_display_font = NULL;
    g_host.ui_headline_font = NULL;
    g_host.ui_title_font = NULL;
    g_host.ui_body_font = NULL;
    g_host.ui_label_font = NULL;
    g_host.ui_caption_font = NULL;
    (void)pxa_esp_font_source_release(&g_host.ui_font_source);
#if defined(CONFIG_LV_USE_FREETYPE) && CONFIG_LV_USE_FREETYPE
    lv_unlock();
#endif
}

typedef struct {
    char identity_key[PXA_HOST_PACKAGE_ID_MAX];
    pxa_component_t component;
    pxa_request_token_t request_token;
    pxa_status_t status;
    size_t payload_size;
    uint8_t payload[];
} pxa_host_system_response_t;

typedef struct {
    char identity_key[PXA_HOST_PACKAGE_ID_MAX];
    pxa_component_t component;
    pxa_request_token_t request_token;
    uint16_t opcode;
    size_t payload_size;
    uint8_t payload[];
} pxa_host_system_event_t;

static int drain_active_events(void);
static void poll_sensors(void);

static void notify_runtime_event(pxa_host_runtime_event_t event,
                                 const char *identity,
                                 uint64_t host_instance_id,
                                 uint8_t stop_reason) {
    pxa_host_runtime_event_fn callback;
    void *context;
    if (identity == NULL || identity[0] == '\0') return;
    portENTER_CRITICAL(&g_runtime_event_lock);
    callback = g_runtime_event_callback;
    context = g_runtime_event_context;
    portEXIT_CRITICAL(&g_runtime_event_lock);
    if (callback != NULL) callback(context, event, identity,
                                   host_instance_id, stop_reason);
    if (event == PXA_HOST_RUNTIME_START_FAILED)
        pxa_esp_ui_shell_dismiss_app_launch(identity);
}

static int system_caller_for_component(pxa_component_t component,
                                       pxa_host_system_caller_t *output) {
    const pxa_package_manifest_t *manifest =
        g_host.activation.active_manifest;
    uint16_t index;
    if (output == NULL || manifest == NULL ||
        manifest->management_key_id == NULL || manifest->app_id.data == NULL ||
        manifest->app_id.size == 0 ||
        manifest->app_id.size >= sizeof(output->app_id) ||
        g_host.activation.coordinator == NULL) {
        return 0;
    }
    memset(output, 0, sizeof(*output));
    output->runtime_component = component;
    memcpy(output->publisher_root, manifest->management_key_id,
           sizeof(output->publisher_root));
    memcpy(output->app_id, manifest->app_id.data, manifest->app_id.size);
    for (index = 0; index < manifest->component_count; ++index) {
        const pxa_bytes_t id = manifest->components[index].id;
        pxa_component_t found = PXA_COMPONENT_INVALID;
        uint64_t instance_id = 0;
        if (id.data == NULL || id.size == 0 ||
            id.size >= sizeof(output->component_id)) {
            continue;
        }
        if (pxa_activation_find(g_host.activation.coordinator, id,
                                &instance_id, &found) == PXA_STATUS_OK &&
            found == component) {
            memcpy(output->component_id, id.data, id.size);
            return 1;
        }
    }
    return 0;
}

static pxa_status_t host_system_control(
    void *context, pxa_runtime_t *runtime, pxa_component_t component,
    const pxa_message_view_t *message) {
    pxa_host_system_request_fn callback;
    void *callback_context;
    pxa_host_system_caller_t caller;
    pxa_status_t status;
    (void)context;
    if (runtime == NULL || message == NULL || message->request_token == 0)
        return PXA_STATUS_INVALID_ARGUMENT;
    if (message->opcode != PXA_HOST_SYSTEM_INTENT_START &&
        message->opcode != PXA_HOST_SYSTEM_SERVICE_INVOKE &&
        message->opcode != PXA_HOST_SYSTEM_TOPIC_PUBLISH &&
        message->opcode != PXA_HOST_SYSTEM_TOPIC_SUBSCRIBE &&
        message->opcode != PXA_HOST_SYSTEM_TOPIC_UNSUBSCRIBE &&
        message->opcode != PXA_HOST_SYSTEM_SERVICE_REGISTER &&
        message->opcode != PXA_HOST_SYSTEM_SERVICE_UNREGISTER &&
        message->opcode != PXA_HOST_SYSTEM_SERVICE_COMPLETE)
        return PXA_STATUS_UNSUPPORTED;
    if (!system_caller_for_component(component, &caller))
        return PXA_STATUS_NOT_FOUND;
    status = pxa_request_begin(runtime, component, message->request_token,
                               PXA_HOST_SYSTEM_SERVICE_ID, message->opcode, 0);
    if (status != PXA_STATUS_OK) return status;
    portENTER_CRITICAL(&g_system_request_lock);
    callback = g_system_request_callback;
    callback_context = g_system_request_context;
    portEXIT_CRITICAL(&g_system_request_lock);
    if (callback != NULL &&
        callback(callback_context, &caller, message->opcode,
                 message->request_token, message->payload.data,
                 message->payload.size)) {
        return PXA_STATUS_OK;
    }
    status = pxa_request_complete(runtime, component, message->request_token,
                                  PXA_STATUS_UNAVAILABLE, NULL, 0);
    if (status != PXA_STATUS_OK)
        (void)pxa_request_cancel(runtime, component, message->request_token);
    return PXA_STATUS_OK;
}

static void complete_system_request(pxa_host_system_response_t *response) {
    pxa_status_t status;
    if (response == NULL) return;
    if (g_host.activation.runtime != NULL &&
        strcmp(g_host.activation.active_identity, response->identity_key) == 0 &&
        pxa_request_is_active(g_host.activation.runtime, response->component,
                              response->request_token)) {
        status = pxa_request_complete(
            g_host.activation.runtime, response->component,
            response->request_token, response->status,
            response->status == PXA_STATUS_OK ? response->payload : NULL,
            response->status == PXA_STATUS_OK ? response->payload_size : 0);
        if (status != PXA_STATUS_OK) {
            (void)pxa_request_cancel(g_host.activation.runtime,
                                     response->component,
                                     response->request_token);
        }
    }
    free(response);
}

/* The queue carries a private instance id and path. Only the read handle
 * and display name cross into the application. */
static void post_file_view(pxa_component_t component, pxa_bytes_t request) {
    if (request.size < 10 || request.size > 8u + PXA_FILE_VIEW_SCOPED_PREFIX + PXA_FILE_VIEW_PATH_BYTES ||
        pxa_read_u64(request.data) != g_host.activation.active_instance_id)
        return;
    const uint8_t *source=request.data+8;
    size_t length=request.size-9;
    if (source[length] || !pxa_file_view_valid_source(source,length)) return;
    const uint64_t epoch=source[0] ? 0 : pxa_read_u64(source+1);
    if (epoch) { source+=PXA_FILE_VIEW_SCOPED_PREFIX; length-=PXA_FILE_VIEW_SCOPED_PREFIX; }
    const char *path=(const char*)source;
    const char *name = strrchr(path, '/');
    if (!name || !*++name) return;
    const size_t name_size = (size_t)(path + length - name);
    if (name_size > PXA_FILE_VIEW_NAME_BYTES) return;
    uint8_t payload[PXA_FILE_VIEW_RESULT_BYTES + PXA_FILE_VIEW_NAME_BYTES];
    pxa_handle64_t handle = 0;
    uint64_t size = 0;
    pxa_status_t status = pxa_esp_fs_roots_open_view(g_host.activation.services.fs_roots,
        component, path, epoch, &handle, &size);
    pxa_write_u32(payload, (uint32_t)status);
    size_t payload_size = 4;
    if (status == PXA_STATUS_OK) {
        pxa_write_u64(payload + 4, handle);
        pxa_write_u64(payload + 12, size);
        memcpy(payload + PXA_FILE_VIEW_RESULT_BYTES, name, name_size);
        payload_size = PXA_FILE_VIEW_RESULT_BYTES + name_size;
    }
    status = pxa_event_post_message(g_host.activation.runtime, component,
        PXA_HOST_SYSTEM_SERVICE_ID, PXA_SYSTEM_FILE_VIEW_EVENT, 0,
        (pxa_bytes_t){payload, payload_size}, 1, 0);
    if (status != PXA_STATUS_OK && handle)
        (void)pxa_handle_close64(g_host.activation.runtime, component, handle);
}

static void post_system_event(pxa_host_system_event_t *event) {
    pxa_component_t component;
    if (event == NULL) return;
    if (g_host.activation.runtime != NULL &&
        strcmp(g_host.activation.active_identity, event->identity_key) == 0) {
        component = event->component == PXA_COMPONENT_INVALID
                        ? g_host.activation.active_component
                        : event->component;
        if (component == PXA_COMPONENT_INVALID) {
            free(event);
            return;
        }
        if (event->opcode == PXA_SYSTEM_FILE_VIEW_EVENT)
            post_file_view(component, (pxa_bytes_t){event->payload, event->payload_size});
        else
            (void)pxa_event_post_message(
                g_host.activation.runtime, component,
                PXA_HOST_SYSTEM_SERVICE_ID, event->opcode, event->request_token,
                (pxa_bytes_t){event->payload, event->payload_size}, 1, 0);
        drain_active_events();
    }
    free(event);
}
static portMUX_TYPE g_pointer_mailbox_lock = portMUX_INITIALIZER_UNLOCKED;
static portMUX_TYPE g_clock_slots_lock = portMUX_INITIALIZER_UNLOCKED;
/* Serialize stop/start against both the runtime thread and esp_timer task. */
static pthread_mutex_t g_clock_timer_lock = PTHREAD_MUTEX_INITIALIZER;
static void rearm_clock_timer(void);
static portMUX_TYPE g_public_state_lock = portMUX_INITIALIZER_UNLOCKED;
static portMUX_TYPE g_process_state_lock = portMUX_INITIALIZER_UNLOCKED;
static portMUX_TYPE g_wamr_watchdog_lock = portMUX_INITIALIZER_UNLOCKED;
static uint32_t g_net_completion_ready;
static uint32_t g_assets_completion_ready;
static uint32_t g_surface_release_ready;

static void enter_wamr_watchdog_critical(void *context) {
    portENTER_CRITICAL((portMUX_TYPE *)context);
}

static void leave_wamr_watchdog_critical(void *context) {
    portEXIT_CRITICAL((portMUX_TYPE *)context);
}

static void *esp_alloc(size_t size) {
    void *memory = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (memory == NULL) {
        memory = heap_caps_malloc(size, MALLOC_CAP_8BIT);
    }
    return memory;
}

static void *ipc_alloc(void *context, size_t size) {
    (void)context;
    return esp_alloc(size);
}

static void ipc_release(void *context, void *memory) {
    (void)context;
    free(memory);
}

/* Keep the raw 4-byte-aligned ESP allocation so realloc can grow it in place,
 * while exposing the 8-byte-aligned address required by WAMR. */
typedef struct {
    void *raw_memory;
    size_t size;
} pxa_esp_wamr_allocation_header_t;

_Static_assert((PXA_ESP_WAMR_ALLOC_ALIGNMENT &
                (PXA_ESP_WAMR_ALLOC_ALIGNMENT - 1u)) == 0,
               "WAMR allocation alignment must be a power of two");
_Static_assert(PXA_ESP_WAMR_ALLOC_ALIGNMENT >=
                   _Alignof(pxa_esp_wamr_allocation_header_t),
               "WAMR allocation alignment must cover its private header");

static size_t esp_wamr_allocation_size(size_t size) {
    const size_t overhead = sizeof(pxa_esp_wamr_allocation_header_t) +
                            PXA_ESP_WAMR_ALLOC_ALIGNMENT - 1u;
    return size > SIZE_MAX - overhead ? 0 : size + overhead;
}

static void *esp_wamr_aligned_memory(void *raw_memory) {
    const uintptr_t first =
        (uintptr_t)raw_memory + sizeof(pxa_esp_wamr_allocation_header_t);
    const uintptr_t aligned =
        (first + PXA_ESP_WAMR_ALLOC_ALIGNMENT - 1u) &
        ~(uintptr_t)(PXA_ESP_WAMR_ALLOC_ALIGNMENT - 1u);
    return (void *)aligned;
}

static void *esp_wamr_alloc(void *context, size_t size) {
    const size_t allocation_size = esp_wamr_allocation_size(size);
    void *raw_memory;
    (void)context;
    if (allocation_size == 0) return NULL;
    raw_memory = heap_caps_malloc(allocation_size,
                                  MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (raw_memory == NULL) {
        ESP_LOGE(PXA_ESP_HOST_TAG,
                 "WAMR allocation failed: bytes=%u free_psram=%u largest_psram=%u",
                 (unsigned)size,
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));
        return NULL;
    }
    {
        void *memory = esp_wamr_aligned_memory(raw_memory);
        pxa_esp_wamr_allocation_header_t *header =
            (pxa_esp_wamr_allocation_header_t *)memory - 1;
        header->raw_memory = raw_memory;
        header->size = size;
        return memory;
    }
}

static void *esp_wamr_realloc(void *context, void *memory, size_t size) {
    pxa_esp_wamr_allocation_header_t *previous_header;
    pxa_esp_wamr_allocation_header_t *resized_header;
    size_t allocation_size;
    size_t previous_offset;
    size_t copy_size;
    void *resized_raw;
    void *resized_memory;
    (void)context;
    if (memory == NULL) return esp_wamr_alloc(context, size);
    if (size == 0) {
        previous_header =
            (pxa_esp_wamr_allocation_header_t *)memory - 1;
        heap_caps_free(previous_header->raw_memory);
        return NULL;
    }
    allocation_size = esp_wamr_allocation_size(size);
    if (allocation_size == 0) return NULL;
    previous_header = (pxa_esp_wamr_allocation_header_t *)memory - 1;
    previous_offset =
        (size_t)((uint8_t *)memory -
                 (uint8_t *)previous_header->raw_memory);
    copy_size = previous_header->size < size ? previous_header->size : size;
    resized_raw = heap_caps_realloc(previous_header->raw_memory,
                                    allocation_size,
                                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (resized_raw == NULL) {
        ESP_LOGE(PXA_ESP_HOST_TAG,
                 "WAMR reallocation failed: previous=%u bytes=%u free_psram=%u largest_psram=%u",
                 (unsigned)previous_header->size, (unsigned)size,
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));
        return NULL;
    }
    resized_memory = esp_wamr_aligned_memory(resized_raw);
    resized_header =
        (pxa_esp_wamr_allocation_header_t *)resized_memory - 1;
    if (resized_memory != (uint8_t *)resized_raw + previous_offset)
        memmove(resized_memory, (uint8_t *)resized_raw + previous_offset,
                copy_size);
    resized_header->raw_memory = resized_raw;
    resized_header->size = size;
    return resized_memory;
}

static void esp_wamr_free(void *context, void *memory) {
    pxa_esp_wamr_allocation_header_t *header;
    (void)context;
    if (memory == NULL) return;
    header = (pxa_esp_wamr_allocation_header_t *)memory - 1;
    heap_caps_free(header->raw_memory);
}

static void *esp_activation_alloc(void *context, size_t size) {
    (void)context;
    return esp_alloc(size);
}

static void esp_activation_free(void *context, void *memory) {
    (void)context;
    free(memory);
}

static void *activation_alloc(size_t size) {
    return pxa_host_activation_arena_allocate(
        &g_host.activation.activation_memory, size);
}

static void *activation_workspace_alloc(void *context, size_t size) {
    return pxa_host_activation_arena_allocate(
        (pxa_host_activation_arena_t *)context, size);
}

static int activation_memory_begin(void *manifest_workspace,
                                   size_t manifest_workspace_size,
                                   void *encoded, size_t encoded_size) {
    return pxa_host_activation_arena_begin(
        &g_host.activation.activation_memory, manifest_workspace,
        manifest_workspace_size, encoded, encoded_size);
}

static void activation_memory_release_all(void) {
    pxa_host_activation_arena_release_all(&g_host.activation.activation_memory);
}

static void activation_state_reset(void) {
    pxa_host_activation_allocate_fn allocate =
        g_host.activation.activation_memory.allocate;
    pxa_host_activation_release_fn release =
        g_host.activation.activation_memory.release;
    void *allocator_context =
        g_host.activation.activation_memory.allocator_context;
    memset(&g_host.activation, 0, sizeof(g_host.activation));
    if (allocate != NULL && release != NULL) {
        (void)pxa_host_activation_arena_init(
            &g_host.activation.activation_memory, allocator_context,
            allocate, release);
    }
}

static void *esp_ui_alloc(void *context, size_t size) {
    (void)context;
    return esp_alloc(size);
}

static void esp_ui_free(void *context, void *memory) {
    (void)context;
    free(memory);
}

static void *esp_artifact_alloc(void *context, size_t size) {
    (void)context;
    return esp_alloc(size);
}

static void esp_artifact_free(void *context, void *memory) {
    (void)context;
    free(memory);
}

static uint64_t host_now_us(void *context) {
    (void)context;
    return (uint64_t)esp_timer_get_time();
}

static uint64_t host_clock_ms(void *context) {
    (void)context;
    return (uint64_t)(esp_timer_get_time() / 1000);
}

/* Instance IDs are process-monotonic so queued events from a stopped
 * activation cannot become valid again after a Package switch. */
static uint64_t allocate_instance_id(void) {
    uint64_t instance_id = ++g_host.last_instance_id;
    if (instance_id == 0) instance_id = ++g_host.last_instance_id;
    return instance_id;
}

static void public_state_snapshot(pxa_esp_host_public_state_t *output) {
    if (output == NULL) return;
    portENTER_CRITICAL(&g_public_state_lock);
    *output = g_host.public_state;
    portEXIT_CRITICAL(&g_public_state_lock);
}

static uint64_t active_input_instance_id(void) {
    portENTER_CRITICAL(&g_public_state_lock);
    const uint64_t instance_id = g_host.public_state.main_active
                                     ? g_host.public_state.main_instance_id : 0;
    portEXIT_CRITICAL(&g_public_state_lock);
    return instance_id;
}

static void publish_active_state(void) {
    pxa_esp_host_public_state_t state;
    memset(&state, 0, sizeof(state));
    snprintf(state.identity, sizeof(state.identity), "%s",
             g_host.activation.active_identity);
    snprintf(state.name, sizeof(state.name), "%s",
             g_host.activation.active_name);
    state.main_instance_id = g_host.activation.active_instance_id;
    state.permission_count =
        g_host.activation.services.declaration_count;
    state.package_active = 1;
    state.main_active = 1;
    portENTER_CRITICAL(&g_public_state_lock);
    g_host.public_state = state;
    portEXIT_CRITICAL(&g_public_state_lock);
    notify_runtime_event(PXA_HOST_RUNTIME_STARTED, state.identity,
                         state.main_instance_id, PXA_STOP_NORMAL);
}

/* The observer snapshot must not become part of a retained launch frame. */
static __attribute__((noinline)) void publish_main_stopped(void) {
    char identity[PXA_ESP_HOST_MAX_APP_ID];
    uint64_t instance_id;
    snprintf(identity, sizeof(identity), "%s",
             g_host.activation.active_identity);
    portENTER_CRITICAL(&g_public_state_lock);
    instance_id = g_host.public_state.main_instance_id;
    g_host.public_state.main_active = 0;
    g_host.public_state.volume_key_capture_active = 0;
    g_host.public_state.controller_input_active = 0;
    portEXIT_CRITICAL(&g_public_state_lock);
    notify_runtime_event(PXA_HOST_RUNTIME_STOPPED, identity, instance_id,
                         PXA_STOP_NORMAL);
}

static void unpublish_active_state(void) {
    portENTER_CRITICAL(&g_public_state_lock);
    memset(&g_host.public_state, 0, sizeof(g_host.public_state));
    portEXIT_CRITICAL(&g_public_state_lock);
}

static void wake_runtime_thread(void) {
    TaskHandle_t task;
    portENTER_CRITICAL(&g_process_state_lock);
    task = g_host.runtime_task;
    portEXIT_CRITICAL(&g_process_state_lock);
    if (task != NULL) xTaskNotifyGive(task);
}

/* Each service publishes work before marking its flag. One pending wake
 * covers the burst. A producer that races the owner's exchange rearms it. */
static void mark_completion_ready(uint32_t *flag) {
    if (!__atomic_exchange_n(flag, 1u, __ATOMIC_RELEASE))
        wake_runtime_thread();
}

static bool take_completion_ready(uint32_t *flag) {
    return __atomic_load_n(flag, __ATOMIC_RELAXED) &&
           __atomic_exchange_n(flag, 0u, __ATOMIC_ACQUIRE);
}

static void on_surface_release_ready(void *context) {
    (void)context;
    mark_completion_ready(&g_surface_release_ready);
}

static int32_t flush_ready_surface_releases(void) {
    /* Both the cooperative and callback paths run on the runtime owner.
     * A full Guest mailbox leaves its buffer queued. Retry on the next
     * owner turn even when the display has not released another buffer. */
    static bool retry;
    if (!take_completion_ready(&g_surface_release_ready) && !retry) return 0;
    int32_t released = g_host.activation.services.surface ?
        pxa_surface_service_flush_releases(g_host.activation.services.surface) : 0;
    retry = released < 0;
    return released;
}

static int post_command(const pxa_esp_host_command_t *command) {
    int posted = g_host.queue != NULL &&
                 xQueueSendToBack(g_host.queue, command, 0) == pdTRUE;
    if (posted) wake_runtime_thread();
    return posted;
}

static void store_install_notify(pxa_esp_store_job_t *job, uint8_t phase) {
    pxa_esp_host_command_t command = {0};
    command.type = (uint8_t)PXA_ESP_HOST_CMD_STORE_INSTALL;
    command.payload.store_install.job = job;
    command.payload.store_install.phase = phase;
    if (phase == 4u)
        command.payload.store_install.downloaded_bytes = job->downloaded_bytes;
    if (g_host.queue != NULL &&
        xQueueSendToBack(g_host.queue, &command,
                         phase == 4u ? 0 : portMAX_DELAY) == pdTRUE)
        wake_runtime_thread();
}

static pxa_esp_store_download_entry_t *store_download_find(
    const uint8_t *filename, size_t length) {
    if (filename == NULL || length != 19u) return NULL;
    for (size_t index = 0; index < PXA_ESP_STORE_DOWNLOAD_SLOTS; ++index) {
        pxa_esp_store_download_entry_t *entry = &g_store_downloads[index];
        if (strlen(entry->filename) == length &&
            memcmp(entry->filename, filename, length) == 0 &&
            strcmp(entry->owner, g_host.activation.active_identity) == 0)
            return entry;
    }
    return NULL;
}

static pxa_esp_store_download_entry_t *store_download_free(void) {
    for (size_t index = 0; index < PXA_ESP_STORE_DOWNLOAD_SLOTS; ++index)
        if (g_store_downloads[index].filename[0] == '\0')
            return &g_store_downloads[index];
    return NULL;
}

typedef struct {
    uint8_t payload[3072];
    size_t length;
    size_t count;
} store_inventory_t;

typedef struct {
    const char *app_id;
    char identity[PXA_ESP_PACKAGE_ID_BYTES];
    char name[PXA_ESP_PACKAGE_NAME_BYTES];
    char version[PXA_ESP_PACKAGE_VERSION_BYTES];
    uint8_t matches;
    bool built_in;
} store_uninstall_target_t;

static bool store_uninstall_target_visit(const pxa_esp_package_record_t *record,
                                         void *context) {
    store_uninstall_target_t *target = context;
    if (!record->installed || (strchr(target->app_id,':') ? strcmp(record->id,target->app_id) : strcmp(record->app_id,target->app_id)) != 0)
        return true;
    if (++target->matches != 1u) return false;
    snprintf(target->identity, sizeof(target->identity), "%s", record->id);
    snprintf(target->name, sizeof(target->name), "%s", record->name);
    snprintf(target->version, sizeof(target->version), "%s", record->version);
    target->built_in = record->built_in;
    return true;
}

static bool store_inventory_visit(const pxa_esp_package_record_t *record,
                                  void *context) {
    store_inventory_t *inventory = context;
    size_t app_length, version_length, identity_length;
    if (!record->installed) return true;
    app_length = strlen(record->app_id);
    version_length = strlen(record->version);
    identity_length = strlen(record->id);
    if (app_length > 64u || version_length > 31u || identity_length > 129u ||
        inventory->length + 12u + app_length + version_length + identity_length >
            sizeof(inventory->payload) || inventory->count == 12u) return false;
    uint8_t *out = inventory->payload + inventory->length;
    out[0] = (uint8_t)app_length;
    out[1] = (uint8_t)version_length;
    out[2] = (uint8_t)identity_length;
    for (size_t byte = 0; byte < 8u; ++byte)
        out[3u + byte] = (uint8_t)(record->release_sequence >> (byte * 8u));
    out[11] = record->built_in ? 0u : 1u;
    memcpy(out + 12u, record->app_id, app_length);
    memcpy(out + 12u + app_length, record->version, version_length);
    memcpy(out + 12u + app_length + version_length, record->id, identity_length);
    inventory->length += 12u + app_length + version_length + identity_length;
    inventory->count++;
    return true;
}

/* Store requests are serialized by the runtime. Keep Flash I/O on an
 * internal stack; selected boards reserve it before SRAM fragmentation. */
#if CONFIG_PXA_STORE_WORKER_RESERVED_STACK
static DRAM_ATTR StackType_t g_store_worker_stack[
    PXA_STORE_WORKER_STACK_BYTES / sizeof(StackType_t)];
static DRAM_ATTR StaticTask_t g_store_worker_control;
static DRAM_ATTR StaticQueue_t g_store_worker_queue_control;
static DRAM_ATTR uint8_t g_store_worker_queue_storage[sizeof(pxa_esp_store_job_t *)];
static QueueHandle_t g_store_worker_queue;
static TaskHandle_t g_store_worker_task;

static void reserved_store_worker(void *context) {
    (void)context;
    for (;;) {
        pxa_esp_store_job_t *job = NULL;
        if (xQueueReceive(g_store_worker_queue, &job, portMAX_DELAY) == pdTRUE) {
            /* A cancellation during HTTP may leave a wakeup behind. The new
             * job has not shown a prompt yet; its cancelled flag is retained. */
            (void)ulTaskNotifyTake(pdTRUE, 0);
            pxa_esp_store_run_job(job);
        }
    }
}
#endif

static BaseType_t store_start_worker(pxa_esp_store_job_t *job) {
#if CONFIG_PXA_STORE_WORKER_RESERVED_STACK
    if (!g_store_worker_queue)
        g_store_worker_queue = xQueueCreateStatic(1, sizeof(job),
            g_store_worker_queue_storage, &g_store_worker_queue_control);
    if (!g_store_worker_queue) return pdFAIL;
    if (!g_store_worker_task)
        g_store_worker_task = xTaskCreateStatic(reserved_store_worker,
            "pxa-store-install", PXA_STORE_WORKER_STACK_BYTES, NULL, 3,
            g_store_worker_stack, &g_store_worker_control);
    if (!g_store_worker_task) return pdFAIL;
    job->worker = g_store_worker_task;
    return xQueueSendToBack(g_store_worker_queue, &job, 0);
#else
    return xTaskCreate(pxa_esp_store_worker, "pxa-store-install",
                      PXA_STORE_WORKER_STACK_BYTES, job, 3, &job->worker);
#endif
}

static pxa_status_t store_begin_request(pxa_runtime_t *runtime,
                                        pxa_component_t component,
                                        const pxa_message_view_t *message,
                                        size_t payload_capacity) {
    uint16_t wire_profile = 0;
    pxa_status_t status = pxa_component_wire_profile(runtime, component,
                                                   &wire_profile);
    if (status != PXA_STATUS_OK) return status;
    if (wire_profile == 1)
        return pxa_request_begin_reserved(
            runtime, component, message->request_token,
            PXA_STORE_INSTALL_SERVICE_ID, message->opcode, 0,
            payload_capacity);
    return pxa_request_begin(runtime, component, message->request_token,
                             PXA_STORE_INSTALL_SERVICE_ID, message->opcode,
                             0);
}

static pxa_status_t store_complete_now(pxa_runtime_t *runtime,
                                       pxa_component_t component,
                                       const pxa_message_view_t *message,
                                       const void *payload, size_t length) {
    pxa_status_t result = store_begin_request(runtime, component, message,
                                              length);
    if (result != PXA_STATUS_OK) return result;
    result = pxa_request_commit(runtime, component, message->request_token);
    if (result != PXA_STATUS_OK) return result;
    return pxa_request_complete(runtime, component, message->request_token,
                                PXA_STATUS_OK, payload, length);
}

static void copy_utf8_c_string(char *output, size_t capacity,
                               const char *value);

static bool store_installer_authorized_visit(
    const pxa_esp_package_record_t *record, void *context) {
    bool *authorized = context;
    if (strcmp(record->id, g_host.activation.active_identity) != 0)
        return true;
    *authorized = pxa_esp_store_installer_authorized(
        record, g_host.activation.active_identity);
    return false;
}

static pxa_status_t host_store_install_control(
    void *context, pxa_runtime_t *runtime, pxa_component_t component,
    const pxa_message_view_t *message) {
    pxa_esp_store_job_t *job;
    pxa_status_t status;
    bool authorized = false;
    (void)context;
    if (message == NULL || message->request_token == 0)
        return PXA_STATUS_INVALID_ARGUMENT;
    (void)pxa_esp_package_store_visit(PXA_ESP_PACKAGE_VIEW_RUNNABLE,
                                      store_installer_authorized_visit,
                                      &authorized);
    if (!authorized) return PXA_STATUS_DENIED;
    if (message->opcode == PXA_STORE_CAPABILITIES_REQUEST) {
        uint8_t capabilities[16];
        if (message->payload.size != 0) return PXA_STATUS_INVALID_ARGUMENT;
        pxa_write_u16(capabilities, PXA_STORE_INSTALL_SERVICE_MAJOR);
        pxa_write_u16(capabilities + 2, PXA_STORE_INSTALL_SERVICE_MINOR);
        pxa_write_u32(capabilities + 4, PXA_STORE_CAP_RESOURCE_INSTALL | PXA_STORE_CAP_VOLUME_PLACEMENT | PXA_STORE_CAP_INDEXED_CONTAINER);
        pxa_write_u64(capabilities + 8, PXA_STORE_DOWNLOAD_MAX_BYTES);
        return store_complete_now(runtime, component, message, capabilities, sizeof(capabilities));
    }
    if(!g_store_install && (message->opcode==PXA_STORE_DOWNLOAD_LIST_REQUEST ||
        message->opcode==PXA_STORE_DELETE_REQUEST || message->opcode==PXA_STORE_INSTALL_FILE_REQUEST ||
        message->opcode==PXA_STORE_DOWNLOAD_REQUEST))
        pxa_esp_store_cache_load(g_store_downloads,PXA_ESP_STORE_DOWNLOAD_SLOTS);
    if(message->opcode==PXA_STORE_REGISTER_NAMESPACE_REQUEST) {
        status=pxa_esp_package_store_register_namespace(message->payload.data,message->payload.size);
        if(status!=PXA_STATUS_OK)return status;
        return store_complete_now(runtime,component,message,NULL,0);
    }
    if (message->opcode == PXA_STORE_INSTALLED_LIST_REQUEST) {
        store_inventory_t *inventory;
        if (message->payload.size != 0) return PXA_STATUS_INVALID_ARGUMENT;
        inventory = calloc(1, sizeof(*inventory));
        if (inventory == NULL) return PXA_STATUS_RESOURCE_LIMIT;
        inventory->length = 1u;
        (void)pxa_esp_package_store_visit(PXA_ESP_PACKAGE_VIEW_MANAGED,
                                          store_inventory_visit, inventory);
        inventory->payload[0] = (uint8_t)inventory->count;
        status = store_complete_now(runtime, component, message,
                                    inventory->payload, inventory->length);
        free(inventory);
        return status;
    }
    if (message->opcode == PXA_STORE_DOWNLOAD_LIST_REQUEST) {
        uint8_t payload[1u + PXA_ESP_STORE_DOWNLOAD_SLOTS * 85u] = {0};
        size_t length = 1u;
        if (message->payload.size != 0) return PXA_STATUS_INVALID_ARGUMENT;
        for (size_t index = 0; index < PXA_ESP_STORE_DOWNLOAD_SLOTS; ++index) {
            pxa_esp_store_download_entry_t *entry = &g_store_downloads[index];
            if (entry->filename[0] == '\0' ||
                strcmp(entry->owner, g_host.activation.active_identity) != 0) continue;
            const size_t app_length = strlen(entry->app_id);
            payload[length++] = (uint8_t)app_length;
            memcpy(payload + length, entry->filename, 19u);
            length += 19u;
            memcpy(payload + length, entry->app_id, app_length);
            length += app_length;
            ++payload[0];
        }
        return store_complete_now(runtime, component, message, payload, length);
    }
    if (message->opcode == PXA_STORE_DELETE_REQUEST) {
        pxa_esp_store_download_entry_t *entry;
        if (g_store_install != NULL) return PXA_STATUS_BUSY;
        entry = store_download_find(message->payload.data, message->payload.size);
        if (entry == NULL) return PXA_STATUS_NOT_FOUND;
        status=pxa_esp_store_cache_remove(entry);
        if(status!=PXA_STATUS_OK)return status;
        memset(entry,0,sizeof(*entry));
        return store_complete_now(runtime, component, message, NULL, 0);
    }
    if (message->opcode == PXA_STORE_LAUNCH_REQUEST || message->opcode == PXA_STORE_LAUNCH_IDENTITY_REQUEST) {
        char app_id[130],resolved_app_id[65],identity[PXA_ESP_PACKAGE_ID_BYTES];
        uint8_t publisher_root[32];
        if (message->payload.size == 0 || message->payload.size > (message->opcode==PXA_STORE_LAUNCH_IDENTITY_REQUEST?129u:64u) ||
            memchr(message->payload.data,0,message->payload.size))
            return PXA_STATUS_INVALID_ARGUMENT;
        memcpy(app_id,message->payload.data,message->payload.size);
        app_id[message->payload.size]=0;
        if(message->opcode==PXA_STORE_LAUNCH_IDENTITY_REQUEST && !pxa_package_identity_text_valid(app_id))return PXA_STATUS_INVALID_ARGUMENT;
        status=pxa_esp_package_store_resolve_identity(app_id,publisher_root,
            identity,sizeof(identity),resolved_app_id,sizeof(resolved_app_id));
        if(status!=PXA_STATUS_OK)return status;
        if(!pxa_esp_package_store_is_enabled(identity))return PXA_STATUS_DENIED;
        status=store_complete_now(runtime,component,message,NULL,0);
        if(status==PXA_STATUS_OK)(void)pxa_host_request_launch(identity);
        return status;
    }
    if (message->opcode == PXA_STORE_UNINSTALL_REQUEST || message->opcode == PXA_STORE_UNINSTALL_IDENTITY_REQUEST) {
        store_uninstall_target_t target = {0};
        pxa_esp_ui_permission_prompt_t prompt = {0};
        char app_id[130];
        if (message->payload.size == 0 || message->payload.size > (message->opcode==PXA_STORE_UNINSTALL_IDENTITY_REQUEST?129u:64u) ||
            memchr(message->payload.data, '\0', message->payload.size) != NULL)
            return PXA_STATUS_INVALID_ARGUMENT;
        if (g_store_install != NULL || g_store_uninstall.prompt_id != 0 ||
            g_host.activation.permission_prompt.prompt_id != 0)
            return PXA_STATUS_BUSY;
        memcpy(app_id, message->payload.data, message->payload.size);
        app_id[message->payload.size] = '\0';
        if(message->opcode==PXA_STORE_UNINSTALL_IDENTITY_REQUEST && !pxa_package_identity_text_valid(app_id))return PXA_STATUS_INVALID_ARGUMENT;
        target.app_id = app_id;
        (void)pxa_esp_package_store_visit(PXA_ESP_PACKAGE_VIEW_MANAGED,
                                          store_uninstall_target_visit, &target);
        if (target.matches == 0u) return PXA_STATUS_NOT_FOUND;
        if (target.matches != 1u || target.built_in ||
            strcmp(target.identity, g_host.activation.active_identity) == 0)
            return PXA_STATUS_DENIED;
        status = store_begin_request(runtime, component, message, 0);
        if (status != PXA_STATUS_OK) return status;
        prompt.prompt_id = ++g_host.next_permission_prompt_id;
        if (prompt.prompt_id == 0)
            prompt.prompt_id = ++g_host.next_permission_prompt_id;
        prompt.is_uninstall = 1u;
        copy_utf8_c_string(prompt.app_name, sizeof(prompt.app_name), target.name);
        const bool chinese = g_host.locale[0] == 'z' && g_host.locale[1] == 'h';
        snprintf(prompt.permission_name, sizeof(prompt.permission_name),
                 chinese ? "卸载此应用 (%.20s)？" : "Uninstall this app (%.20s)?",
                 target.version);
        snprintf(prompt.scope, sizeof(prompt.scope),
                 chinese ? "确认后将从设备中删除此应用" :
                           "This app will be removed from this device");
        g_store_uninstall.prompt_id = prompt.prompt_id;
        g_store_uninstall.component = component;
        g_store_uninstall.request_token = message->request_token;
        g_store_uninstall.instance_id = g_host.activation.active_instance_id;
        snprintf(g_store_uninstall.identity, sizeof(g_store_uninstall.identity),
                 "%s", target.identity);
        copy_utf8_c_string(g_store_uninstall.name,
                           sizeof(g_store_uninstall.name), target.name);
        pxa_esp_surface_runtime_modal_enter();
        if (!pxa_esp_ui_shell_post_permission_prompt(&prompt)) {
            pxa_esp_surface_runtime_modal_leave();
            memset(&g_store_uninstall, 0, sizeof(g_store_uninstall));
            status = pxa_request_complete(runtime, component,
                                          message->request_token,
                                          PXA_STATUS_RESOURCE_LIMIT,
                                          NULL, 0);
            return status;
        }
        return PXA_STATUS_OK;
    }
    if (message->opcode == PXA_STORE_INSTALL_FILE_REQUEST) {
        pxa_esp_store_download_entry_t *entry;
        if (g_store_install != NULL || g_store_uninstall.prompt_id != 0)
            return PXA_STATUS_BUSY;
        entry = store_download_find(message->payload.data, message->payload.size);
        if (entry == NULL) return PXA_STATUS_DENIED;
        job = heap_caps_calloc(1, sizeof(*job),MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
        if (job == NULL) return PXA_STATUS_RESOURCE_LIMIT;
        snprintf(job->filename,sizeof(job->filename),"%s",entry->filename);
        snprintf(job->app_id,sizeof(job->app_id),"%s",entry->app_id);
        job->size=entry->size;job->cache_epoch=entry->epoch;job->has_expected_root=1;
        memcpy(job->digest,entry->digest,32);memcpy(job->expected_root,entry->publisher,32);
        status=pxa_esp_store_cache_path(entry->epoch,entry->filename,job->path,sizeof(job->path));
        if(status!=PXA_STATUS_OK) {free(job);return status;}
        status = store_begin_request(runtime, component, message, 0);
        if (status != PXA_STATUS_OK) { free(job); return status; }
        job->component = component;
        job->request_token = message->request_token;
        job->instance_id = g_host.activation.active_instance_id;
        job->separate = 2u;
        job->notify = store_install_notify;
        g_store_install = job;
        if (store_start_worker(job) != pdPASS) {
            g_store_install = NULL;
            status = pxa_request_complete(runtime, component,
                                          message->request_token,
                                          PXA_STATUS_RESOURCE_LIMIT,
                                          NULL, 0);
            free(job);
            return status;
        }
        return PXA_STATUS_OK;
    }
    if (message->opcode != PXA_STORE_INSTALL_REQUEST &&
        message->opcode != PXA_STORE_INSTALL_IDENTITY_REQUEST &&
        message->opcode != PXA_STORE_DOWNLOAD_REQUEST)
        return PXA_STATUS_INVALID_ARGUMENT;
    if (g_store_install != NULL || g_store_uninstall.prompt_id != 0)
        return PXA_STATUS_BUSY;
    if (message->opcode == PXA_STORE_DOWNLOAD_REQUEST && store_download_free() == NULL)
        return PXA_STATUS_RESOURCE_LIMIT;
    job = heap_caps_calloc(1, sizeof(*job),MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
    if (job == NULL) return PXA_STATUS_RESOURCE_LIMIT;
    if (!(message->opcode==PXA_STORE_INSTALL_IDENTITY_REQUEST
        ? pxa_esp_store_job_decode_identity(job,message->payload.data,message->payload.size)
        : pxa_esp_store_job_decode(job, message->payload.data,message->payload.size))) {
        ESP_LOGW(PXA_ESP_HOST_TAG, "Store install request rejected: invalid payload");
        free(job);
        return PXA_STATUS_INVALID_ARGUMENT;
    }
    status = store_begin_request(runtime, component, message,
                                 message->opcode == PXA_STORE_DOWNLOAD_REQUEST
                                     ? 19u : 0u);
    if (status != PXA_STATUS_OK) {
        ESP_LOGW(PXA_ESP_HOST_TAG, "Store request allocation failed: status=%ld",
                 (long)status);
        free(job);
        return status;
    }
    job->component = component;
    job->request_token = message->request_token;
    job->separate = message->opcode == PXA_STORE_DOWNLOAD_REQUEST;
    job->instance_id = g_host.activation.active_instance_id;
    job->notify = store_install_notify;
    g_store_install = job;
    ESP_LOGI(PXA_ESP_HOST_TAG, "Store worker start: internal_free=%u largest=%u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    if (store_start_worker(job) != pdPASS) {
        ESP_LOGW(PXA_ESP_HOST_TAG,
                 "Store worker allocation failed: internal_free=%u largest=%u",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
        g_store_install = NULL;
        status = pxa_request_complete(runtime, component,
                                      message->request_token,
                                      PXA_STATUS_RESOURCE_LIMIT,
                                      NULL, 0);
        free(job);
        return status;
    }
    return PXA_STATUS_OK;
}

static int post_maintenance(pxa_esp_host_command_type_t type) {
    pxa_esp_host_command_t command;
    int marked;
    portENTER_CRITICAL(&g_process_state_lock);
    marked = pxa_host_maintenance_mark(&g_host.maintenance_pending, type);
    portEXIT_CRITICAL(&g_process_state_lock);
    if (!marked) return 1;
    memset(&command, 0, sizeof(command));
    command.type = (uint8_t)type;
    if (post_command(&command)) return 1;
    portENTER_CRITICAL(&g_process_state_lock);
    pxa_host_maintenance_clear(&g_host.maintenance_pending, type);
    portEXIT_CRITICAL(&g_process_state_lock);
    return 0;
}

/* Lifecycle work must not be lost merely because the regular UI command queue
 * is full. The timer only marks it due; the Core owner thread consumes it. */
static void mark_scheduler_maintenance_due(void) {
    portENTER_CRITICAL(&g_process_state_lock);
    g_host.maintenance_pending |= PXA_HOST_SCHEDULER_PENDING;
    portEXIT_CRITICAL(&g_process_state_lock);
    wake_runtime_thread();
}

static int take_scheduler_maintenance_due(void) {
    int pending;
    portENTER_CRITICAL(&g_process_state_lock);
    pending = (g_host.maintenance_pending & PXA_HOST_SCHEDULER_PENDING) != 0;
    g_host.maintenance_pending &= (uint8_t)~PXA_HOST_SCHEDULER_PENDING;
    portEXIT_CRITICAL(&g_process_state_lock);
    return pending;
}

static int take_pending_color_scheme(pxa_ui_color_scheme_t *color_scheme) {
    int pending;
    portENTER_CRITICAL(&g_process_state_lock);
    pending = g_host.color_scheme_pending != 0;
    if (pending && color_scheme != NULL)
        *color_scheme = g_host.pending_color_scheme;
    g_host.color_scheme_pending = 0;
    portEXIT_CRITICAL(&g_process_state_lock);
    return pending;
}

static int take_pending_ui_palette(uint32_t rgba[PXA_UI_THEME_ROLE_COUNT]) {
    int pending;
    portENTER_CRITICAL(&g_process_state_lock);
    pending = g_host.ui_palette_pending != 0;
    if (pending) memcpy(rgba, g_host.pending_ui_palette,
                        sizeof(g_host.pending_ui_palette));
    g_host.ui_palette_pending = 0;
    portEXIT_CRITICAL(&g_process_state_lock);
    return pending;
}

static int take_pending_window_insets(pxa_window_insets_t *safe_insets,
                                      pxa_window_insets_t *system_bar_insets) {
    int pending;
    portENTER_CRITICAL(&g_process_state_lock);
    pending = g_host.window_insets_pending != 0;
    if (pending && safe_insets != NULL)
        *safe_insets = g_host.pending_safe_insets;
    if (pending && system_bar_insets != NULL)
        *system_bar_insets = g_host.pending_system_bar_insets;
    g_host.window_insets_pending = 0;
    portEXIT_CRITICAL(&g_process_state_lock);
    return pending;
}

static void copy_utf8_c_string(char *output, size_t capacity,
                               const char *value) {
    size_t size;
    if (output == NULL || capacity == 0) return;
    if (value == NULL) {
        output[0] = '\0';
        return;
    }
    size = strnlen(value, capacity - 1);
    if (value[size] != '\0') {
        while (size != 0 && ((uint8_t)value[size] & 0xc0u) == 0x80u) --size;
    }
    memcpy(output, value, size);
    output[size] = '\0';
}

#if PXA_ENABLE_PERMISSIONS
static void copy_permission_prompt_text(char *output, size_t capacity,
                                        pxa_bytes_t value,
                                        const char *empty_value) {
    static const char digits[] = "0123456789abcdef";
    size_t index;
    size_t offset = 0;
    int printable = 1;
    if (output == NULL || capacity == 0) return;
    if (value.size == 0) {
        copy_utf8_c_string(output, capacity, empty_value);
        return;
    }
    for (index = 0; index < value.size; ++index) {
        if (value.data[index] < 0x20 || value.data[index] > 0x7e) {
            printable = 0;
            break;
        }
    }
    if (printable) {
        size_t copy_size = value.size < capacity - 1 ? value.size : capacity - 1;
        memcpy(output, value.data, copy_size);
        if (copy_size + 3 < capacity && copy_size < value.size) {
            output[copy_size++] = '.';
            output[copy_size++] = '.';
            output[copy_size++] = '.';
        }
        output[copy_size] = '\0';
        return;
    }
    if (capacity > 1) output[offset++] = '0';
    if (capacity > 2) output[offset++] = 'x';
    for (index = 0; index < value.size && offset + 2 < capacity; ++index) {
        output[offset++] = digits[value.data[index] >> 4];
        output[offset++] = digits[value.data[index] & 0x0f];
    }
    output[offset] = '\0';
}

#endif

static void copy_permission_prompt_name(char *output, size_t capacity,
                                        pxa_bytes_t value,
                                        const char *empty_value) {
    size_t size;
    if (output == NULL || capacity == 0) return;
    if (value.size == 0 || value.data == NULL) {
        copy_utf8_c_string(output, capacity, empty_value);
        return;
    }
    size = value.size < capacity - 1 ? value.size : capacity - 1;
    if (size < value.size) {
        while (size != 0 && (value.data[size] & 0xc0u) == 0x80u) --size;
    }
    if (size == 0) {
        copy_utf8_c_string(output, capacity, empty_value);
        return;
    }
    memcpy(output, value.data, size);
    output[size] = '\0';
}

static void dismiss_runtime_permission_prompt(void) {
#if PXA_ENABLE_PERMISSIONS
    if (g_host.activation.permission_prompt.prompt_id == 0) return;
    pxa_esp_ui_shell_dismiss_permission_prompt(
        g_host.activation.permission_prompt.prompt_id);
    memset(&g_host.activation.permission_prompt, 0, sizeof(g_host.activation.permission_prompt));
    pxa_esp_surface_runtime_modal_leave();
#endif
}

static void dismiss_unresponsive_prompt(void) {
    uint32_t prompt_id;
    portENTER_CRITICAL(&g_wamr_watchdog_lock);
    prompt_id = g_host.unresponsive_prompt_id;
    g_host.unresponsive_prompt_id = 0;
    portEXIT_CRITICAL(&g_wamr_watchdog_lock);
    if (prompt_id != 0) {
        pxa_esp_ui_shell_dismiss_unresponsive_prompt(prompt_id);
        pxa_esp_surface_runtime_modal_leave();
    }
}

#if PXA_ENABLE_PERMISSIONS
static pxa_status_t request_runtime_permission_prompt(
    void *context, pxa_component_t component, pxa_request_token_t request_token,
    pxa_bytes_t app_identity, pxa_bytes_t name, pxa_bytes_t scope) {
    pxa_esp_ui_permission_prompt_t prompt;
    uint32_t prompt_id;
    (void)context;
    if ((g_host.activation.active_component != PXA_COMPONENT_INVALID &&
         component != g_host.activation.active_component) ||
        request_token == 0 ||
        app_identity.size != strlen(g_host.activation.active_identity) ||
        app_identity.size == 0 ||
        memcmp(app_identity.data, g_host.activation.active_identity, app_identity.size) != 0 ||
        (g_host.activation.permission_prompt.prompt_id != 0 ||
         g_store_uninstall.prompt_id != 0 ||
         (g_store_install != NULL && g_store_install->prompt_id != 0))) {
        return PXA_STATUS_BUSY;
    }
    prompt_id = ++g_host.next_permission_prompt_id;
    if (prompt_id == 0) prompt_id = ++g_host.next_permission_prompt_id;
    memset(&prompt, 0, sizeof(prompt));
    prompt.prompt_id = prompt_id;
    copy_utf8_c_string(
        prompt.app_name, sizeof(prompt.app_name),
        g_host.activation.active_name[0] == '\0'
            ? g_host.activation.active_identity
            : g_host.activation.active_name);
    copy_permission_prompt_text(prompt.permission_name,
                                sizeof(prompt.permission_name), name,
                                pxa_esp_host_locale_is_chinese() ?
                                    "未知权限" : "Unknown permission");
    copy_permission_prompt_text(prompt.scope, sizeof(prompt.scope), scope, "-");
#if PXA_GUEST_BLUETOOTH
    if (strcmp(prompt.permission_name, PXA_BLUETOOTH_PERMISSION) == 0 &&
        strcmp(prompt.scope, PXA_BLUETOOTH_SCOPE) == 0) {
        const bool chinese = pxa_esp_host_locale_is_chinese();
        snprintf(prompt.permission_name, sizeof(prompt.permission_name), "%s",
                 chinese ? "蓝牙扫描" : "Bluetooth discovery");
        snprintf(prompt.scope, sizeof(prompt.scope), "%s",
                 chinese ? "附近的设备" : "Nearby devices");
    }
#endif
    if (strcmp(prompt.permission_name, PXA_HAPTICS_PERMISSION) == 0) {
        snprintf(prompt.permission_name, sizeof(prompt.permission_name), "%s",
            pxa_esp_host_locale_is_chinese() ? "振动反馈" : "Vibration feedback");
        if (strcmp(prompt.scope, PXA_HAPTICS_SCOPE) == 0)
            snprintf(prompt.scope, sizeof(prompt.scope), "%s",
                pxa_esp_host_locale_is_chinese() ? "设备振动马达" : "Device actuator");
    }
#if PXA_ENABLE_PERIPHERALS
    if (strcmp(prompt.permission_name, PXA_PERIPHERALS_PERMISSION) == 0) {
        const bool chinese = pxa_esp_host_locale_is_chinese();
        snprintf(prompt.permission_name, sizeof(prompt.permission_name), "%s",
            chinese ? "外设访问" : "Peripheral access");
        const char *label = NULL;
        if (strcmp(prompt.scope, "indicator.rgb") == 0)
            label = chinese ? "板载 RGB 指示灯" : "On-board RGB indicator";
        else if (strcmp(prompt.scope, "indicator.status") == 0)
            label = chinese ? "板载状态灯" : "On-board status indicator";
        else if (strcmp(prompt.scope, "grove.i2c") == 0)
            label = chinese ? "Grove 外接 I2C 设备" : "External Grove I2C devices";
        else if (strcmp(prompt.scope, "camera.jpeg") == 0)
            label = chinese ? "摄像头图像" : "Camera images";
        else if (strcmp(prompt.scope, "vision.inference") == 0)
            label = chinese ? "摄像头视觉识别" : "Camera visual recognition";
        if (label != NULL) snprintf(prompt.scope, sizeof(prompt.scope), "%s", label);
    }
#endif
#if PXA_ENABLE_VOICE_TRIGGER
    if (strcmp(prompt.permission_name, PXA_VT_PERMISSION) == 0) {
        snprintf(prompt.permission_name, sizeof(prompt.permission_name), "%s",
            pxa_esp_host_locale_is_chinese() ? "语音唤醒" : "Voice wake events");
        if (strcmp(prompt.scope, PXA_VT_DEFAULT_SCOPE) == 0)
            snprintf(prompt.scope, sizeof(prompt.scope), "%s",
                pxa_esp_host_locale_is_chinese() ? "设备默认唤醒词" : "Device default wake words");
    }
#endif
    if (pxa_esp_host_locale_is_chinese()) {
        if (strcmp(prompt.permission_name, "net.client") == 0)
            snprintf(prompt.permission_name, sizeof(prompt.permission_name),
                     "网络访问 (net.client)");
        else if (strcmp(prompt.permission_name, "net.socket") == 0)
            snprintf(prompt.permission_name, sizeof(prompt.permission_name), "TCP/TLS 连接");
        else if (strcmp(prompt.permission_name, "net.listen") == 0)
            snprintf(prompt.permission_name, sizeof(prompt.permission_name), "接入连接监听");
        else if (strcmp(prompt.permission_name, "net.datagram") == 0)
            snprintf(prompt.permission_name, sizeof(prompt.permission_name), "UDP 数据报通信");
        else if (strcmp(prompt.permission_name, "net.discovery") == 0)
            snprintf(prompt.permission_name, sizeof(prompt.permission_name), "局域网服务发现");
        else if (strcmp(prompt.permission_name, "device.identity") == 0)
            snprintf(prompt.permission_name, sizeof(prompt.permission_name),
                     "设备标识 (device.identity)");
        else if (strcmp(prompt.permission_name, "audio.playback") == 0)
            snprintf(prompt.permission_name, sizeof(prompt.permission_name),
                     "音频播放");
        else if (strcmp(prompt.permission_name, "audio.capture") == 0)
            snprintf(prompt.permission_name, sizeof(prompt.permission_name),
                     "麦克风录音");
        if (strcmp(prompt.scope, "local-network") == 0)
            snprintf(prompt.scope, sizeof(prompt.scope), "当前局域网");
        else if (strcmp(prompt.scope, "network") == 0)
            snprintf(prompt.scope, sizeof(prompt.scope), "所有 IPv4 网络");
        else if (strcmp(prompt.scope, "media") == 0)
            snprintf(prompt.scope, sizeof(prompt.scope), "媒体音频");
        else if (strcmp(prompt.scope, "microphone") == 0)
            snprintf(prompt.scope, sizeof(prompt.scope), "麦克风");
    }
    g_host.activation.permission_prompt.prompt_id = prompt_id;
    g_host.activation.permission_prompt.component = component;
    g_host.activation.permission_prompt.request_token = request_token;
    pxa_esp_surface_runtime_modal_enter();
    if (!pxa_esp_ui_shell_post_permission_prompt(&prompt)) {
        memset(&g_host.activation.permission_prompt, 0, sizeof(g_host.activation.permission_prompt));
        pxa_esp_surface_runtime_modal_leave();
        return PXA_STATUS_RESOURCE_LIMIT;
    }
    ESP_LOGI(PXA_ESP_HOST_TAG,
             "Runtime permission prompt queued: app=%s permission=%s",
             g_host.activation.active_identity, prompt.permission_name);
    return PXA_STATUS_OK;
}

#endif

bool pxa_esp_host_respond_permission(uint32_t prompt_id, bool granted) {
    pxa_esp_host_command_t command;
    memset(&command, 0, sizeof(command));
    command.type = (uint8_t)PXA_ESP_HOST_CMD_PERMISSION_DECISION;
    command.payload.permission_decision.prompt_id = prompt_id;
    command.payload.permission_decision.granted = granted ? 1u : 0u;
    if (post_command(&command)) return true;
    ESP_LOGW(PXA_ESP_HOST_TAG, "Permission decision queue full: prompt=%u",
             (unsigned)prompt_id);
    return false;
}

bool pxa_esp_host_respond_install(uint32_t prompt_id,bool approved,uint8_t choice) {
    if(choice>=PXA_ESP_INSTALL_CHOICES*PXA_ESP_INSTALL_CHOICES)return false;
    pxa_esp_host_command_t command={0};
    command.type=(uint8_t)PXA_ESP_HOST_CMD_PERMISSION_DECISION;
    command.payload.permission_decision.prompt_id=prompt_id;
    command.payload.permission_decision.granted=approved;
    command.payload.permission_decision.install_choice=choice+1;
    return post_command(&command);
}

bool pxa_esp_host_respond_store_result(uint32_t prompt_id, bool open) {
    return pxa_esp_host_respond_permission(prompt_id, open);
}

bool pxa_esp_host_respond_unresponsive(uint32_t prompt_id, bool wait) {
    pxa_esp_host_command_t command;
    pxa_esp_host_public_state_t public_state;
    int handled;
    int current;
    int cleared = 0;
    portENTER_CRITICAL(&g_wamr_watchdog_lock);
    current = prompt_id != 0 && prompt_id == g_host.unresponsive_prompt_id;
    portEXIT_CRITICAL(&g_wamr_watchdog_lock);
    if (!current) return true;
    if (g_host.engine == NULL) {
        portENTER_CRITICAL(&g_wamr_watchdog_lock);
        if (g_host.unresponsive_prompt_id == prompt_id) {
            g_host.unresponsive_prompt_id = 0;
            cleared = 1;
        }
        portEXIT_CRITICAL(&g_wamr_watchdog_lock);
        if (cleared) pxa_esp_surface_runtime_modal_leave();
        return true;
    }
    public_state_snapshot(&public_state);
    handled = pxa_wamr_engine_resolve_expired_call(
        g_host.engine, wait, host_now_us(NULL));
    if (!wait && handled) {
        /* Only queue a package stop if this decision terminated the reported
         * call. A recovered call must not turn a late click into an app stop. */
        memset(&command, 0, sizeof(command));
        command.type = (uint8_t)PXA_ESP_HOST_CMD_UNRESPONSIVE_STOP;
        snprintf(command.payload.identity.identity,
                 sizeof(command.payload.identity.identity), "%s",
                 public_state.identity);
        if (!post_command(&command)) {
            ESP_LOGW(PXA_ESP_HOST_TAG,
                     "Unresponsive stop queue full: prompt=%u",
                     (unsigned)prompt_id);
            return false;
        }
    }
    portENTER_CRITICAL(&g_wamr_watchdog_lock);
    if (g_host.unresponsive_prompt_id == prompt_id) {
        g_host.unresponsive_prompt_id = 0;
        cleared = 1;
    }
    portEXIT_CRITICAL(&g_wamr_watchdog_lock);
    if (cleared) pxa_esp_surface_runtime_modal_leave();
    ESP_LOGW(PXA_ESP_HOST_TAG, "Guest callback timeout: app=%s action=%s%s",
             public_state.identity[0] == '\0' ? "<none>" :
                                                  public_state.identity,
             wait ? "wait" : "stop", handled ? "" : " (call already ended)");
    return true;
}

/* --- event delivery ---------------------------------------------------- */

static void stop_active(pxa_stop_reason_t reason);
static void begin_graceful_stop(pxa_stop_reason_t reason,
                                uint8_t after_back, uint32_t timeout_ms);

static int close_after_window_event(pxa_component_t component,
                                    const pxa_wamr_event_result_t *result) {
    if (component != g_host.activation.active_component ||
        result->service != PXA_WINDOW_SERVICE_ID ||
        result->opcode != PXA_WINDOW_BACK_REQUESTED ||
        result->request_token != 0 || result->payload_size != 0 ||
        result->guest_result != 0)
        return 0;
    begin_graceful_stop(PXA_STOP_NORMAL, 1, 1200);
    return 1;
}

static void fault_active_component(pxa_component_t component,
                                   pxa_status_t status) {
    ESP_LOGE(PXA_ESP_HOST_TAG,
             "Guest event failed: app=%s component=%u status=%d",
             g_host.activation.active_identity[0] == '\0' ? "<none>" :
                                                   g_host.activation.active_identity,
             (unsigned)component, (int)status);
    pxa_esp_ui_shell_post_toast("应用运行异常", 1800);
    stop_active(PXA_STOP_FAULT);
}

static bool event_delivery_deferred(
    pxa_status_t status, const pxa_wamr_event_result_t *result) {
    return status == PXA_STATUS_WOULD_BLOCK ||
           (status == PXA_STATUS_RESOURCE_LIMIT && result != NULL &&
            result->event_consumed == 0);
}

static int drain_events(pxa_component_t component) {
    if (g_host.cooperative_active || g_host.cooperative_exit_pending) return 0;
    pxa_wamr_event_result_t result;
    const pxa_status_t status = pxa_wamr_engine_deliver_event_result(
        g_host.engine, g_host.activation.runtime, component, &result);
    if (status == PXA_STATUS_OK) {
        if (result.cooperative_cancelled) { cooperative_exit(PXA_STOP_NORMAL); return 0; }
        (void)pxa_ipc_flush(g_host.activation.services.ipc);
        if (close_after_window_event(component, &result)) return 0;
        return 1;
    }
    if (!event_delivery_deferred(status, &result)) {
        fault_active_component(component, status);
    }
    return 0;
}

static uint32_t current_wamr_bytes(void) {
    pxa_wamr_memory_snapshot_t usage;
    return g_host.engine != NULL &&
                   pxa_wamr_engine_memory_snapshot(g_host.engine, &usage) ==
                       PXA_STATUS_OK
               ? usage.current_bytes
               : 0;
}

static void host_log_heap_usage(const char *stage) {
    const uint32_t internal_caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
    const size_t internal_total = heap_caps_get_total_size(internal_caps);
    const size_t internal_free = heap_caps_get_free_size(internal_caps);
    const size_t psram_total = heap_caps_get_total_size(MALLOC_CAP_SPIRAM);
    const size_t psram_free = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
#ifdef MALLOC_CAP_EXEC
    const uint32_t executable_caps = MALLOC_CAP_EXEC;
#else
    /* ESP32-S31 executes AOT code from its unified executable PSRAM range. */
    const uint32_t executable_caps = MALLOC_CAP_SPIRAM;
#endif
    ESP_LOGI(PXA_ESP_HOST_TAG,
             "Heap[%s]: SRAM used=%u free=%u total=%u min_free=%u "
             "largest=%u exec_free=%u exec_largest=%u; "
             "PSRAM used=%u free=%u total=%u min_free=%u largest=%u",
             stage == NULL ? "-" : stage,
             (unsigned)(internal_total - internal_free),
             (unsigned)internal_free, (unsigned)internal_total,
             (unsigned)heap_caps_get_minimum_free_size(internal_caps),
             (unsigned)heap_caps_get_largest_free_block(internal_caps),
             (unsigned)heap_caps_get_free_size(executable_caps),
             (unsigned)heap_caps_get_largest_free_block(executable_caps),
             (unsigned)(psram_total - psram_free), (unsigned)psram_free,
             (unsigned)psram_total,
             (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));
}

static const pxa_package_service_capability_t *find_service_capability(
    const pxa_package_activation_profile_t *host, uint16_t service) {
    size_t index;
    for (index = 0; index < host->service_count; ++index) {
        if (host->services[index].service == service)
            return &host->services[index];
    }
    return NULL;
}

static const char *activation_service_name(uint16_t service_id) {
    switch (service_id) {
        case PXA_WINDOW_SERVICE_ID: return "Window";
        case PXA_UI_SERVICE_ID: return "UI";
        case PXA_DEVICE_SERVICE_ID: return "Device";
        case PXA_STORE_INSTALL_SERVICE_ID: return "Installer";
        default: return "Service";
    }
}

static void log_activation_compatibility(
    const pxa_package_manifest_t *manifest,
    const pxa_package_activation_profile_t *capabilities,
    const pxa_package_host_profile_t *host,
    char *reason, size_t reason_size) {
    uint16_t component_index;
    if (reason_size != 0) reason[0] = '\0';
    for (component_index = 0; component_index < manifest->component_count;
         ++component_index) {
        const pxa_package_component_t *component =
            &manifest->components[component_index];
        uint16_t requirement_index;
        for (requirement_index = 0;
             requirement_index < component->service_count;
             ++requirement_index) {
            const pxa_package_service_requirement_t *requirement =
                &component->services[requirement_index];
            const pxa_package_service_capability_t *capability =
                find_service_capability(capabilities, requirement->service);
            if (capability == NULL) {
                if (reason_size != 0 && reason[0] == '\0')
                    snprintf(reason, reason_size, "%s(%u) 服务不可用",
                             activation_service_name(requirement->service),
                             (unsigned)requirement->service);
                ESP_LOGE(PXA_ESP_HOST_TAG,
                         "Compatibility: component=%.*s service=%u is absent",
                         (int)component->id.size,
                         (const char *)component->id.data,
                         (unsigned)requirement->service);
                continue;
            }
            if (capability->version.major != requirement->min_version.major ||
                capability->version.major != requirement->max_version.major ||
                capability->version.minor < requirement->min_version.minor ||
                capability->version.minor > requirement->max_version.minor ||
                (requirement->required_features & ~capability->features) != 0) {
                if (reason_size != 0 && reason[0] == '\0') {
                    if (capability->version.major != requirement->min_version.major ||
                        capability->version.minor < requirement->min_version.minor ||
                        capability->version.minor > requirement->max_version.minor) {
                        snprintf(reason, reason_size,
                                 "%s(%u) 需要 %u.%u，设备为 %u.%u",
                                 activation_service_name(requirement->service),
                                 (unsigned)requirement->service,
                                 (unsigned)requirement->min_version.major,
                                 (unsigned)requirement->min_version.minor,
                                 (unsigned)capability->version.major,
                                 (unsigned)capability->version.minor);
                    } else {
                        snprintf(reason, reason_size,
                                 "%s(%u) 缺少所需能力",
                                 activation_service_name(requirement->service),
                                 (unsigned)requirement->service);
                    }
                }
                ESP_LOGE(PXA_ESP_HOST_TAG,
                         "Compatibility: component=%.*s service=%u "
                         "requires=%u.%u-%u.%u features=0x%08x%08x "
                         "host=%u.%u features=0x%08x%08x",
                         (int)component->id.size,
                         (const char *)component->id.data,
                         (unsigned)requirement->service,
                         (unsigned)requirement->min_version.major,
                         (unsigned)requirement->min_version.minor,
                         (unsigned)requirement->max_version.major,
                         (unsigned)requirement->max_version.minor,
                         (unsigned)(requirement->required_features >> 32),
                         (unsigned)requirement->required_features,
                         (unsigned)capability->version.major,
                         (unsigned)capability->version.minor,
                         (unsigned)(capability->features >> 32),
                         (unsigned)capability->features);
            }
        }
        {
            const pxa_package_artifact_t *artifact = NULL;
            if (pxa_package_artifact_select(component, host, &artifact) !=
                PXA_STATUS_OK) {
                if (reason_size != 0 && reason[0] == '\0')
                    snprintf(reason, reason_size, "没有适用于 %.*s 的安装包",
                             (int)host->target.size, (const char *)host->target.data);
                ESP_LOGE(PXA_ESP_HOST_TAG,
                         "Compatibility: component=%.*s has no artifact for "
                         "target=%.*s engine=%.*s abi=%.*s",
                         (int)component->id.size,
                         (const char *)component->id.data,
                         (int)host->target.size,
                         (const char *)host->target.data,
                         (int)host->engine.size,
                         (const char *)host->engine.data,
                         (int)host->engine_abi.size,
                         (const char *)host->engine_abi.data);
            }
        }
    }
}

static pxa_status_t activate_component_profiled(
    pxa_bytes_t component_id, uint64_t instance_id,
    pxa_component_t *component_output) {
    const size_t internal_before =
        heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    const size_t psram_before =
        heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    const uint32_t wamr_before = current_wamr_bytes();
    const pxa_status_t status = pxa_activation_activate(
        g_host.activation.coordinator, component_id, instance_id,
        component_output);
    const size_t internal_after =
        heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    const size_t psram_after = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    const uint32_t wamr_after = current_wamr_bytes();
    const int psram_delta =
        psram_after <= psram_before ? (int)(psram_before - psram_after)
                                    : -(int)(psram_after - psram_before);
    const int internal_delta =
        internal_after <= internal_before
            ? (int)(internal_before - internal_after)
            : -(int)(internal_after - internal_before);
    const int wamr_delta =
        wamr_after >= wamr_before ? (int)(wamr_after - wamr_before)
                                  : -(int)(wamr_before - wamr_after);
    ESP_LOGI(PXA_ESP_HOST_TAG,
             "Component memory: id=%.*s status=%d sram_delta=%d "
             "free_sram=%u largest_sram=%u psram_delta=%d free_psram=%u "
             "largest_psram=%u wamr_delta=%d wamr_current=%u",
             (int)component_id.size, (const char *)component_id.data,
             (int)status, internal_delta, (unsigned)internal_after,
             (unsigned)heap_caps_get_largest_free_block(
                 MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             psram_delta, (unsigned)psram_after,
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM),
             wamr_delta, (unsigned)wamr_after);
    return status;
}

static int track_active_component(pxa_component_t component) {
    size_t index;
    if (component == PXA_COMPONENT_INVALID) return 0;
    for (index = 0; index < g_host.activation.active_component_count; ++index) {
        if (g_host.activation.active_components[index] == component) return 1;
    }
    if (g_host.activation.active_component_count >=
        g_host.activation.active_component_capacity) {
        return 0;
    }
    g_host.activation.active_components[g_host.activation.active_component_count++] = component;
    return 1;
}

static void untrack_active_component(pxa_component_t component) {
    size_t index;
    for (index = 0; index < g_host.activation.active_component_count; ++index) {
        if (g_host.activation.active_components[index] == component) {
            memmove(&g_host.activation.active_components[index],
                    &g_host.activation.active_components[index + 1u],
                    (size_t)(g_host.activation.active_component_count - index - 1u) *
                        sizeof(g_host.activation.active_components[0]));
            --g_host.activation.active_component_count;
            return;
        }
    }
}

static void clear_component_timer_slots(pxa_component_t component);

static pxa_status_t resolve_ipc_endpoint(void *context,
                                         pxa_bytes_t endpoint_name,
                                         pxa_component_t *provider_output) {
    const pxa_package_ipc_endpoint_t *endpoint = NULL;
    pxa_component_t provider = PXA_COMPONENT_INVALID;
    uint64_t instance_id = 0;
    pxa_status_t status;
    uint16_t index;
    int activated = 0;
    (void)context;
    if (provider_output == NULL) return PXA_STATUS_INVALID_ARGUMENT;
    *provider_output = PXA_COMPONENT_INVALID;
    if (g_host.activation.active_manifest == NULL ||
        g_host.activation.coordinator == NULL) {
        return PXA_STATUS_BAD_STATE;
    }
    for (index = 0;
         index < g_host.activation.active_manifest->ipc_endpoint_count;
         ++index) {
        const pxa_package_ipc_endpoint_t *candidate =
            &g_host.activation.active_manifest->ipc_endpoints[index];
        if (candidate->name.size == endpoint_name.size &&
            memcmp(candidate->name.data, endpoint_name.data,
                   endpoint_name.size) == 0) {
            endpoint = candidate;
            break;
        }
    }
    if (endpoint == NULL) return PXA_STATUS_NOT_FOUND;
    status = pxa_activation_find(g_host.activation.coordinator,
                                 endpoint->component_id, &instance_id,
                                 &provider);
    if (status == PXA_STATUS_NOT_FOUND) {
        instance_id = allocate_instance_id();
        status = activate_component_profiled(endpoint->component_id,
                                              instance_id, &provider);
        activated = status == PXA_STATUS_OK;
    }
    if (status == PXA_STATUS_OK && !track_active_component(provider)) {
        if (activated) {
            (void)pxa_activation_deactivate(
                g_host.activation.coordinator, endpoint->component_id,
                PXA_STOP_FAULT);
            clear_component_timer_slots(provider);
        }
        status = PXA_STATUS_RESOURCE_LIMIT;
    }
    if (status != PXA_STATUS_OK) {
        ESP_LOGW(PXA_ESP_HOST_TAG,
                 "IPC endpoint activation failed: endpoint=%.*s "
                 "component=%.*s status=%d",
                 (int)endpoint_name.size, (const char *)endpoint_name.data,
                 (int)endpoint->component_id.size,
                 (const char *)endpoint->component_id.data, (int)status);
        return status;
    }
    *provider_output = provider;
    ESP_LOGI(PXA_ESP_HOST_TAG,
             "IPC endpoint ready: endpoint=%.*s component=%.*s "
             "instance=%08x%08x",
             (int)endpoint_name.size, (const char *)endpoint_name.data,
             (int)endpoint->component_id.size,
             (const char *)endpoint->component_id.data,
             (unsigned)(instance_id >> 32), (unsigned)instance_id);
    return PXA_STATUS_OK;
}

static void clear_component_timer_slots(pxa_component_t component) {
    portENTER_CRITICAL(&g_clock_slots_lock);
    pxa_host_clock_slots_clear_component(&g_host.clock_slots, component);
    portEXIT_CRITICAL(&g_clock_slots_lock);
    rearm_clock_timer();
}

static int allocate_job_slots(uint16_t count) {
    if (count == 0) return 1;
    g_host.activation.active_jobs = activation_alloc(
        (size_t)count * sizeof(g_host.activation.active_jobs[0]));
    g_host.activation.job_stop_at_ms = activation_alloc(
        (size_t)count * sizeof(g_host.activation.job_stop_at_ms[0]));
    g_host.activation.job_force_stop_at_ms = activation_alloc(
        (size_t)count * sizeof(g_host.activation.job_force_stop_at_ms[0]));
    g_host.activation.active_work = activation_alloc(
        (size_t)count * sizeof(g_host.activation.active_work[0]));
    g_host.activation.work_result = activation_alloc(
        (size_t)count * sizeof(g_host.activation.work_result[0]));
    if (g_host.activation.active_jobs == NULL ||
        g_host.activation.job_stop_at_ms == NULL ||
        g_host.activation.job_force_stop_at_ms == NULL ||
        g_host.activation.active_work == NULL ||
        g_host.activation.work_result == NULL) {
        return 0;
    }
    memset(g_host.activation.active_jobs, 0,
           (size_t)count * sizeof(g_host.activation.active_jobs[0]));
    memset(g_host.activation.job_stop_at_ms, 0,
           (size_t)count * sizeof(g_host.activation.job_stop_at_ms[0]));
    memset(g_host.activation.job_force_stop_at_ms, 0,
           (size_t)count * sizeof(g_host.activation.job_force_stop_at_ms[0]));
    memset(g_host.activation.active_work, 0,
           (size_t)count * sizeof(g_host.activation.active_work[0]));
    memset(g_host.activation.work_result, 0,
           (size_t)count * sizeof(g_host.activation.work_result[0]));
    return 1;
}

static int job_component_slot(pxa_bytes_t component_id) {
    uint16_t index;
    for (index = 0; index < g_host.activation.services.job_component_count; ++index) {
        size_t name_size = strlen(g_host.activation.services.job_components[index]);
        if (name_size == component_id.size &&
            memcmp(g_host.activation.services.job_components[index], component_id.data,
                   component_id.size) == 0) {
            return (int)index;
        }
    }
    return -1;
}

static int has_active_jobs(void) {
    uint16_t index;
    for (index = 0; index < g_host.activation.services.job_component_count; ++index) {
        if (g_host.activation.active_jobs[index] != PXA_COMPONENT_INVALID) return 1;
    }
    return 0;
}

static pxa_status_t complete_work(void *context, pxa_component_t component,
                                  uint32_t work_id,
                                  pxa_work_result_t result) {
    uint16_t index;
    (void)context;
    for (index = 0;
         index < g_host.activation.services.job_component_count; ++index) {
        if (g_host.activation.active_jobs[index] == component &&
            g_host.activation.active_work[index].id == work_id &&
            g_host.activation.work_result[index] == 0) {
            g_host.activation.work_result[index] = result;
            return PXA_STATUS_OK;
        }
    }
    if (g_host.activation.activating_job_slot >= 0 &&
        (uint16_t)g_host.activation.activating_job_slot <
            g_host.activation.services.job_component_count &&
        g_host.activation
                .active_work[g_host.activation.activating_job_slot].id ==
            work_id &&
        g_host.activation.work_result[
            g_host.activation.activating_job_slot] == 0) {
        g_host.activation.work_result[
            g_host.activation.activating_job_slot] = result;
        return PXA_STATUS_OK;
    }
    return PXA_STATUS_NOT_FOUND;
}

static void defer_work(const pxa_scheduler_entry_t *entry) {
    (void)pxa_scheduler_defer(g_host.activation.services.scheduler, entry,
                              PXA_SCHEDULER_DEFAULT_MIN_DELAY_MS);
}

static pxa_status_t cancel_work(void *context, uint32_t work_id) {
    uint16_t index;
    (void)context;
    for (index = 0;
         index < g_host.activation.services.job_component_count; ++index) {
        if (g_host.activation.active_jobs[index] != PXA_COMPONENT_INVALID &&
            g_host.activation.active_work[index].id == work_id &&
            g_host.activation.work_result[index] == 0) {
            g_host.activation.work_result[index] = PXA_WORK_RESULT_FAILURE;
            return PXA_STATUS_OK;
        }
    }
    return PXA_STATUS_NOT_FOUND;
}

static void finish_job(uint16_t index, pxa_work_result_t result) {
    const pxa_component_t component = g_host.activation.active_jobs[index];
    const pxa_scheduler_entry_t entry =
        g_host.activation.active_work[index];
    pxa_status_t status;
    if (component == PXA_COMPONENT_INVALID) return;
    if (result == PXA_WORK_RESULT_RETRY &&
        entry.attempt < entry.max_attempts) {
        status = pxa_scheduler_retry(g_host.activation.services.scheduler,
                                     &entry);
    } else {
        status = pxa_scheduler_finish(g_host.activation.services.scheduler,
                                      entry.id);
    }
    if (status != PXA_STATUS_OK && status != PXA_STATUS_NOT_FOUND) {
        ESP_LOGW(PXA_ESP_HOST_TAG,
                 "Work completion persistence failed: id=%u status=%d",
                 (unsigned)entry.id, (int)status);
        return;
    }
    (void)pxa_activation_deactivate(
        g_host.activation.coordinator,
        (pxa_bytes_t){
            (const uint8_t *)g_host.activation.services.job_components[index],
            strlen(g_host.activation.services.job_components[index])},
        PXA_STOP_NORMAL);
    clear_component_timer_slots(component);
    untrack_active_component(component);
    g_host.activation.active_jobs[index] = PXA_COMPONENT_INVALID;
    g_host.activation.job_stop_at_ms[index] = 0;
    g_host.activation.job_force_stop_at_ms[index] = 0;
    memset(&g_host.activation.active_work[index], 0,
           sizeof(g_host.activation.active_work[index]));
    g_host.activation.work_result[index] = 0;
}

static void maintain_jobs(void) {
    const uint64_t now_ms = host_clock_ms(NULL);
    uint16_t index;
    for (index = 0; index < g_host.activation.services.job_component_count; ++index) {
        const pxa_component_t component = g_host.activation.active_jobs[index];
        const pxa_scheduler_entry_t *entry =
            &g_host.activation.active_work[index];
        if (component == PXA_COMPONENT_INVALID) continue;
        if (g_host.activation.work_result[index] != 0) {
            finish_job(index, g_host.activation.work_result[index]);
        } else if (now_ms >= g_host.activation.job_stop_at_ms[index]) {
            if (g_host.activation.job_force_stop_at_ms[index] == 0) {
                if (pxa_scheduler_post_work_stop(
                        g_host.activation.services.scheduler, component,
                        entry->id,
                        g_host.activation.job_stop_at_ms[index]) ==
                    PXA_STATUS_OK) {
                    g_host.activation.job_force_stop_at_ms[index] =
                        now_ms + PXA_ESP_HOST_WORK_CANCEL_GRACE_MS;
                } else {
                    finish_job(index, PXA_WORK_RESULT_RETRY);
                }
            } else if (now_ms >=
                       g_host.activation.job_force_stop_at_ms[index]) {
                finish_job(index, PXA_WORK_RESULT_RETRY);
            }
        }
    }
}

static void refresh_input_capture_state(void) {
    uint64_t events = 0;
    if (g_host.activation.ui_component != PXA_COMPONENT_INVALID &&
        g_host.activation.active_component != PXA_COMPONENT_INVALID)
        events = pxa_ui_subscribed_events(g_host.activation.services.ui,
            g_host.activation.ui_component, PXA_UI_PRIMARY_SURFACE, 1u);
    portENTER_CRITICAL(&g_public_state_lock);
    if (g_host.public_state.main_active) {
        g_host.public_state.volume_key_capture_active = (events & PXA_UI_EVENT_MASK_KEY) != 0;
        g_host.public_state.controller_input_active = (events & PXA_UI_EVENT_MASK_CONTROLLER_STATE) != 0;
    }
    portEXIT_CRITICAL(&g_public_state_lock);
}

static int drain_active_events(void) {
    if (g_host.cooperative_active || g_host.cooperative_exit_pending) return 0;
    uint8_t round;
    const uint64_t started_us = host_now_us(NULL);
    for (round = 0; round < PXA_ESP_HOST_EVENT_DRAIN_ROUNDS; ++round) {
        size_t index;
        int delivered = 0;
        if (g_host.activation.services.assets) pxa_assets_service_poll(g_host.activation.services.assets);
        if (g_host.activation.services.audio) pxa_audio_service_poll(g_host.activation.services.audio);
        pxa_video_service_dispatch(g_host.activation.services.video);
        if (g_host.activation.services.storage) pxa_storage_service_poll(g_host.activation.services.storage);
        if (g_host.activation.services.fs) pxa_fs_service_poll(g_host.activation.services.fs);
        poll_sensors();
#if PXA_ENABLE_VOICE_TRIGGER
        if (g_host.activation.services.voice_trigger)
            (void)pxa_vt_service_poll(g_host.activation.services.voice_trigger, host_now_us(NULL));
#endif
        for (index = 0; index < g_host.activation.active_component_count; ++index) {
            pxa_wamr_event_result_t result;
            const pxa_status_t status = pxa_wamr_engine_deliver_event_result(
                g_host.engine, g_host.activation.runtime,
                g_host.activation.active_components[index], &result);
            if (status == PXA_STATUS_OK) {
                if (result.cooperative_cancelled) { cooperative_exit(PXA_STOP_NORMAL); return 0; }
                delivered = 1;
                (void)pxa_ipc_flush(g_host.activation.services.ipc);
                if (close_after_window_event(g_host.activation.active_components[index], &result))
                    return 0;
            }
            else if (!event_delivery_deferred(status, &result)) {
                fault_active_component(g_host.activation.active_components[index], status);
                return 0;
            }
        }
        /* An immediate response can resume another synchronous Flash block.
         * Return to the command queue after a slow callback so input and
         * lifecycle work are serviced between blocks. Fast drains keep their
         * established three-round batch. */
        if (!delivered || host_now_us(NULL) - started_us >= 8000) break;
    }
    pxa_esp_fs_roots_poll(g_host.activation.services.fs_roots);
    if (g_host.activation.services.storage) pxa_storage_service_poll(g_host.activation.services.storage);
    if (g_host.activation.services.fs) pxa_fs_service_poll(g_host.activation.services.fs);
    /* Guest callbacks can start/cancel decoding even on the final drain round.
     * A ready file needs another owner turn; a blocked stream waits for its
     * native I/O wake. No Guest timer or image-specific worker is required. */
    if (g_host.activation.services.assets &&
        pxa_assets_service_poll(g_host.activation.services.assets)) {
        mark_completion_ready(&g_assets_completion_ready);
    }
    pxa_esp_ime_drain();
    /* A subscription may have opened in the final Guest callback. */
    poll_sensors();
    refresh_input_capture_state();
    return 1;
}

static void on_assets_completion_ready(void *context) {
    (void)context;
    mark_completion_ready(&g_assets_completion_ready);
}

static void on_net_completion_ready(void *context) {
    (void)context;
    /* The owner loop drains this flag before its command queue. A second
     * maintenance command per body chunk only repeats that work. */
    mark_completion_ready(&g_net_completion_ready);
}

static void drain_net_completions(void) {
    pxa_component_t affected[PXA_ESP_NET_MAX_PENDING];
    size_t count = 0;
    pxa_status_t status;
    if (g_host.activation.services.net == NULL) return;
    status = pxa_net_poll(g_host.activation.services.net, affected,
                          PXA_ESP_NET_MAX_PENDING, &count);
    if (g_host.activation.services.lease != NULL) {
        pxa_component_t waiting[PXA_ESP_NET_MAX_PENDING];
        size_t waiting_count = 0;
        (void)pxa_lease_revoke_expired(g_host.activation.services.lease,
            waiting, PXA_ESP_NET_MAX_PENDING, &waiting_count);
        if (waiting_count != 0) drain_active_events();
    }
    if (status != PXA_STATUS_OK) {
        ESP_LOGW(PXA_ESP_HOST_TAG,
                 "Network completion poll failed: status=%d", (int)status);
    } else if (count != 0) {
        ESP_LOGI(PXA_ESP_HOST_TAG,
                 "Network completion delivered: components=%u",
                 (unsigned)count);
    }
    /* Assets may be the direct stream consumer, with no Net wait request. */
    drain_active_events();
}

/* --- synchronous LVGL executor ----------------------------------------- */

static pxa_status_t esp_lvgl_execute_locked(
    pxa_lvgl_ui_execute_callback_fn callback, void *callback_data,
    void *user_data) {
    (void)user_data;
    lv_lock();
    callback(callback_data);
    lv_unlock();
    return PXA_STATUS_OK;
}

static pxa_status_t esp_lvgl_execute(
    pxa_lvgl_ui_execute_callback_fn callback, void *callback_data,
    void *user_data) {
    const pxa_status_t status =
        esp_lvgl_execute_locked(callback, callback_data, user_data);
    pxa_esp_surface_require_composition();
    return status;
}

static pxa_status_t esp_lvgl_execute_canvas(
    pxa_lvgl_ui_execute_callback_fn callback, void *callback_data, void *user_data) {
#if LV_USE_OS == LV_OS_FREERTOS
    if (__atomic_load_n(&g_canvas_covered_top, __ATOMIC_ACQUIRE) > 0) {
        /* The regular LVGL lock waits indefinitely. During an opaque pull,
         * let the Guest refill audio if the renderer still owns that mutex. */
        SemaphoreHandle_t lock = LV_GLOBAL_DEFAULT()->lv_general_mutex.xMutex;
        if (lock != NULL) {
            if (xSemaphoreTakeRecursive(lock, pdMS_TO_TICKS(8)) != pdTRUE)
                return PXA_STATUS_WOULD_BLOCK;
            callback(callback_data);
            lv_unlock();
            pxa_esp_surface_require_composition();
            return PXA_STATUS_OK;
        }
    }
#endif
    return esp_lvgl_execute(callback, callback_data, user_data);
}

pxa_status_t pxa_esp_host_inspect_ui(char *output, size_t capacity, size_t *size) {
    if (!g_host.initialized || !g_host.ui_adapter) return PXA_STATUS_BAD_STATE;
    return pxa_lvgl_ui_inspect_json(g_host.ui_adapter, output, capacity, size);
}

static bool provide_ui_alpha_plane(
    void *context, pxa_esp_surface_ui_alpha_plane_t *output) {
    pxa_lvgl_ui_alpha_plane_t plane;
    pxa_esp_host_t *host = (pxa_esp_host_t *)context;
    if (output == NULL || host == NULL || host->ui_adapter == NULL)
        return false;
    memset(output, 0, sizeof(*output));
    if (!pxa_lvgl_ui_alpha_plane(host->ui_adapter, &plane)) return true;
    output->pixels = plane.pixels;
    output->alpha = plane.alpha;
    output->pixel_stride_bytes = plane.pixel_stride_bytes;
    output->alpha_stride_bytes = plane.alpha_stride_bytes;
    output->x = plane.x;
    output->y = plane.y;
    output->width = plane.width;
    output->height = plane.height;
    output->opacity = 255;
    output->visible = 1;
    output->revision = plane.revision;
    return true;
}

/* --- pointer ------------------------------------------------------------ */

/* The Canvas callback runs on the LVGL task while guest callbacks run on the
 * PXA owner task. Keep edge events in order, but collapse only contiguous
 * movement when the guest cannot keep up with the sampling rate. */
static TickType_t cap_pointer_wait(TickType_t wait) {
    const uint64_t now = host_now_us(NULL);
    portENTER_CRITICAL(&g_pointer_mailbox_lock);
    const uint64_t remaining = pxa_host_pointer_wait_us(&g_host.pointer_mailbox,
        now, PXA_ESP_HOST_POINTER_MOVE_MIN_INTERVAL_US);
    portEXIT_CRITICAL(&g_pointer_mailbox_lock);
    if (remaining == UINT64_MAX) return wait;
    const uint64_t tick_us = (uint64_t)portTICK_PERIOD_MS * 1000u;
    const TickType_t ticks = (TickType_t)((remaining + tick_us - 1u) / tick_us);
    return ticks < wait ? ticks : wait;
}

static void clear_pointer_mailbox(void) {
    portENTER_CRITICAL(&g_pointer_mailbox_lock);
    pxa_host_pointer_mailbox_reset(&g_host.pointer_mailbox);
    portEXIT_CRITICAL(&g_pointer_mailbox_lock);
}

static void queue_ui_pointer(uint32_t surface, uint32_t node,
                             const uint8_t *value, size_t value_size) {
    pxa_host_pointer_event_t event;
    uint64_t timestamp_us;
    uint8_t phase;
    if (value == NULL || value_size != 12) return;
    const uint64_t instance_id = active_input_instance_id();
    if (instance_id == 0) return;
    phase = value[1];
    memset(&event, 0, sizeof(event));
    event.surface = surface;
    event.node = node;
    event.id = value[0];
    event.phase = phase;
    event.x = (int32_t)pxa_read_u32(value + 4);
    event.y = (int32_t)pxa_read_u32(value + 8);
    event.instance_id = instance_id;
    timestamp_us = pxa_lvgl_ui_event_timestamp_us(g_host.ui_adapter);
    event.timestamp_us = timestamp_us != 0 ? timestamp_us : host_now_us(NULL);
    if (phase != PXA_HOST_POINTER_MOVE_PHASE) {
        ESP_LOGD(PXA_ESP_HOST_TAG, "pointer queued id=%u phase=%u x=%d y=%d",
                 (unsigned)event.id, (unsigned)event.phase, (int)event.x, (int)event.y);
    }
    portENTER_CRITICAL(&g_pointer_mailbox_lock);
    /* New streams can shorten the owner's timed wait. A coalesced move
     * keeps its original deadline. Notifications are latched across sleep. */
    const uint8_t count = g_host.pointer_mailbox.count;
    const int wake = pxa_host_pointer_mailbox_push(&g_host.pointer_mailbox, &event) &&
        (phase != PXA_HOST_POINTER_MOVE_PHASE || g_host.pointer_mailbox.count != count ||
         pxa_host_pointer_mailbox_move_is_due(&g_host.pointer_mailbox,
             event.timestamp_us, PXA_ESP_HOST_POINTER_MOVE_MIN_INTERVAL_US));
    portEXIT_CRITICAL(&g_pointer_mailbox_lock);
    if (wake) wake_runtime_thread();
}

static void *allocate_ui_event_text(size_t size) {
    void *memory = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    return memory != NULL ? memory : heap_caps_malloc(size, MALLOC_CAP_8BIT);
}

static void on_ui_event(uint32_t surface, uint32_t node,
                        pxa_ui_event_kind_t kind, uint16_t flags,
                        const void *value, size_t value_size,
                        void *user_data) {
    pxa_esp_host_command_t command;
    uint64_t timestamp_us;
    (void)user_data;
    if (kind == PXA_UI_EVENT_POINTER) {
        queue_ui_pointer(surface, node, (const uint8_t *)value, value_size);
        return;
    }
    const uint64_t instance_id = active_input_instance_id();
    if (instance_id == 0) return;
    memset(&command, 0, sizeof(command));
    command.type = (uint8_t)PXA_ESP_HOST_CMD_UI_EVENT;
    command.payload.ui_event.surface = surface;
    command.payload.ui_event.node = node;
    command.payload.ui_event.kind = kind;
    command.payload.ui_event.flags = flags;
    command.payload.ui_event.instance_id = instance_id;
    command.payload.ui_event.value =
        value_size >= 4 ? (int32_t)pxa_read_u32(value) : 0;
    if (kind == PXA_UI_EVENT_TEXT &&
        !pxa_host_ui_event_set_text(&command.payload.ui_event, value, value_size,
                                    allocate_ui_event_text)) {
        ESP_LOGE(PXA_ESP_HOST_TAG, "UI text event allocation or limit failed");
        return;
    }
    timestamp_us = pxa_lvgl_ui_event_timestamp_us(g_host.ui_adapter);
    command.payload.ui_event.timestamp_us =
        timestamp_us != 0 ? timestamp_us : host_now_us(NULL);
    if (!post_command(&command)) {
        pxa_host_ui_event_release_text(&command.payload.ui_event, free);
        ESP_LOGE(PXA_ESP_HOST_TAG, "Reliable UI event queue is full");
    }
}

/* --- window backend ----------------------------------------------------- */

static void update_window_snapshot(
    pxa_component_t component, const pxa_window_configuration_t *configuration);

static void split_display_insets(const pxa_window_insets_t *combined,
                                uint32_t bars[4], uint32_t gestures[4]) {
    pxa_host_window_split_ui_insets(combined, bars, gestures,
#if CONFIG_PXSYS_REFERENCE_UI_NAVIGATION_GESTURES
        1,
#else
        0,
#endif
#if CONFIG_PXSYS_REFERENCE_UI_NAVIGATION_GESTURES && CONFIG_PXSYS_REFERENCE_UI_BACK_GESTURE
        1
#else
        0
#endif
    );
}

static void release_window_orientation(void) {
    if (!g_host.window_orientation_foreground && !g_host.window_orientation_restore_pending)
        return;
    g_host.window_orientation_foreground = 0;
    /* A busy display can reject the switch. Retry from lifecycle maintenance
     * even after the guest and its Window service have been destroyed. */
    g_host.window_orientation_restore_pending =
        !pxa_port_set_orientation(PXA_ORIENTATION_SYSTEM);
}

static pxa_status_t apply_guest_window_configuration(
    const pxa_window_configuration_t *configuration, uint8_t foreground) {
    pxa_host_window_changed_fn callback;
    void *callback_context;
    if (configuration == NULL) return PXA_STATUS_INVALID_ARGUMENT;
    if (foreground) {
        if (!pxa_port_set_orientation(configuration->orientation_preference))
            return PXA_STATUS_UNSUPPORTED;
        g_host.window_orientation_foreground = 1;
        g_host.window_orientation_restore_pending = 0;
    } else {
        pxa_port_display_t state;
        uint8_t resolved;
        if (!pxa_port_get_display(&state) ||
            !pxa_display_resolve_rotation(state.native_width, state.native_height, 0,
                state.rotation, configuration->orientation_preference,
                state.supported_rotations, &resolved)) return PXA_STATUS_UNSUPPORTED;
    }
    portENTER_CRITICAL(&g_window_changed_lock);
    callback = g_window_changed_callback;
    callback_context = g_window_changed_context;
    portEXIT_CRITICAL(&g_window_changed_lock);
    if (callback != NULL)
        callback(callback_context, g_host.activation.active_identity, configuration);
    if (!foreground) return PXA_STATUS_OK;
    /* configure() commits its candidate after this callback returns. Publish
     * that candidate now; periodic refreshes below read the committed value. */
    update_window_snapshot(g_host.activation.active_component, configuration);
    /* Apply UI metrics after configure() commits and the Guest callback exits.
     * Retain a newer board/profile update if one is already pending. */
    portENTER_CRITICAL(&g_process_state_lock);
    if (!g_host.window_insets_pending) {
        g_host.pending_safe_insets = g_host.safe_insets;
        g_host.pending_system_bar_insets = g_host.system_bar_insets;
    }
    g_host.window_insets_pending = 1;
    portEXIT_CRITICAL(&g_process_state_lock);
    wake_runtime_thread();
    return PXA_STATUS_OK;
}

static pxa_status_t host_window_apply(
    void *context, const pxa_window_configuration_t *configuration) {
    (void)context;
    portENTER_CRITICAL(&g_process_state_lock);
    const uint8_t foreground = g_host.ui_foreground_requested;
    portEXIT_CRITICAL(&g_process_state_lock);
    return apply_guest_window_configuration(configuration, foreground);
}

static pxa_status_t host_window_toast(void *context, const char *text,
                                      uint32_t duration_ms) {
    (void)context;
    /* Guest notices cannot cover a native authorization decision. The App
     * retains its error state and can present it after the dialog closes. */
    if (g_host.activation.permission_prompt.prompt_id || g_store_uninstall.prompt_id ||
        (g_store_install && g_store_install->prompt_id)) return PXA_STATUS_BUSY;
    pxa_esp_ui_shell_post_toast(text, duration_ms);
    return PXA_STATUS_OK;
}

static int host_window_snapshot(pxa_window_snapshot_t *snapshot) {
    lv_display_t *display;
    int32_t logical_width;
    int32_t logical_height;
    int32_t pixel_width;
    int32_t pixel_height;

    if (snapshot == NULL) return 0;
    memset(snapshot, 0, sizeof(*snapshot));
    /* The PXA runtime is separate from the LVGL owner task. Reading display
     * state under LVGL's lock makes rotation and resolution changes atomic. */
    lv_lock();
    display = lv_display_get_default();
    if (display == NULL) {
        lv_unlock();
        return 0;
    }
    logical_width = lv_display_get_horizontal_resolution(display);
    logical_height = lv_display_get_vertical_resolution(display);
    pixel_width = lv_display_get_physical_horizontal_resolution(display);
    pixel_height = lv_display_get_physical_vertical_resolution(display);
    lv_unlock();
    if (logical_width <= 0 || logical_height <= 0) return 0;

    snapshot->logical_width = (uint32_t)logical_width;
    snapshot->logical_height = (uint32_t)logical_height;
    snapshot->pixel_width = pixel_width > 0 ? (uint32_t)pixel_width
                                            : snapshot->logical_width;
    snapshot->pixel_height = pixel_height > 0 ? (uint32_t)pixel_height
                                              : snapshot->logical_height;
    /* Canvas commands and pointer events both use LVGL logical pixels. */
    snapshot->density_numerator = 1;
    snapshot->density_denominator = 1;
    if (logical_width > logical_height) {
        snapshot->orientation = PXA_WINDOW_ORIENTATION_LANDSCAPE;
    } else if (logical_height > logical_width) {
        snapshot->orientation = PXA_WINDOW_ORIENTATION_PORTRAIT;
    }
    snapshot->focused = 1;
    {
        pxa_port_display_t state;
        if (pxa_port_get_display(&state)) {
            snapshot->rotation = state.rotation;
            snapshot->supported_rotations = state.supported_rotations;
            snapshot->native_width = state.native_width;
            snapshot->native_height = state.native_height;
            /* Window coordinates are logical LVGL pixels (density 1), even
             * when the panel's physical-resolution getter remains native. */
            snapshot->pixel_width = snapshot->logical_width;
            snapshot->pixel_height = snapshot->logical_height;
        }
        snapshot->orientation = pxa_display_shape(snapshot->logical_width,
                                                   snapshot->logical_height);
    }
    portENTER_CRITICAL(&g_process_state_lock);
    if (g_host.window_insets_valid) {
        snapshot->safe_insets = g_host.window_insets_pending ? g_host.pending_safe_insets : g_host.safe_insets;
        snapshot->system_bar_insets = g_host.window_insets_pending ? g_host.pending_system_bar_insets : g_host.system_bar_insets;
    }
    portEXIT_CRITICAL(&g_process_state_lock);
    return 1;
}

static void update_window_snapshot(
    pxa_component_t component, const pxa_window_configuration_t *configuration) {
    pxa_window_snapshot_t snapshot;
    pxa_window_configuration_t current;
    pxa_status_t status;
    if (g_host.activation.services.window == NULL || component == PXA_COMPONENT_INVALID ||
        !host_window_snapshot(&snapshot)) {
        return;
    }
    if (configuration == NULL &&
        pxa_window_get_configuration(g_host.activation.services.window, component, &current) ==
            PXA_STATUS_OK)
        configuration = &current;
    if (configuration != NULL) {
#if CONFIG_PXSYS_REFERENCE_UI_NAVIGATION_GESTURES
        pxa_host_window_apply_bar_mode(&snapshot, configuration, 1);
#else
        pxa_host_window_apply_bar_mode(&snapshot, configuration, 0);
#endif
    }
    status = pxa_window_update_snapshot(g_host.activation.services.window, component, &snapshot);
    if (status != PXA_STATUS_OK && status != PXA_STATUS_NOT_FOUND) {
        ESP_LOGW(PXA_ESP_HOST_TAG,
                 "Window metrics update failed: component=%u status=%d",
                 (unsigned)component, (int)status);
    }
}

/* --- clock / timer slots ------------------------------------------------ */

#if PXA_ESP_ACCEPTANCE_PERF
#define PXA_GUEST_PERF_FRAME_START UINT32_C(0x70)
#define PXA_GUEST_PERF_UPDATE_END UINT32_C(0x71)
#define PXA_GUEST_PERF_RAYCAST_START UINT32_C(0x72)
#define PXA_GUEST_PERF_RAYCAST_END UINT32_C(0x73)
#define PXA_GUEST_PERF_FRAME_END UINT32_C(0x74)

typedef struct {
    pxa_component_t component;
    uint64_t frame_start_us;
    uint64_t update_end_us;
    uint64_t raycast_start_us;
    uint64_t raycast_end_us;
} pxa_guest_perf_trace_t;

static pxa_guest_perf_trace_t g_guest_perf_trace;

static void trace_guest_perf_marker(pxa_component_t component,
                                    pxa_request_token_t request_token, uint64_t now_us) {
    if (request_token == PXA_GUEST_PERF_FRAME_START) {
        g_guest_perf_trace = (pxa_guest_perf_trace_t){
            .component = component,
            .frame_start_us = now_us,
        };
        return;
    }
    if (component != g_guest_perf_trace.component ||
        g_guest_perf_trace.frame_start_us == 0) {
        return;
    }
    switch (request_token) {
        case PXA_GUEST_PERF_UPDATE_END:
            g_guest_perf_trace.update_end_us = now_us;
            break;
        case PXA_GUEST_PERF_RAYCAST_START:
            g_guest_perf_trace.raycast_start_us = now_us;
            break;
        case PXA_GUEST_PERF_RAYCAST_END:
            g_guest_perf_trace.raycast_end_us = now_us;
            break;
        case PXA_GUEST_PERF_FRAME_END:
            if (g_guest_perf_trace.frame_start_us <=
                    g_guest_perf_trace.update_end_us &&
                g_guest_perf_trace.update_end_us <=
                    g_guest_perf_trace.raycast_start_us &&
                g_guest_perf_trace.raycast_start_us <
                    g_guest_perf_trace.raycast_end_us &&
                g_guest_perf_trace.raycast_end_us <= now_us) {
                ESP_LOGI("PxaGuestPerf",
                         "component=%u update_us=%llu raycast_us=%llu "
                         "total_us=%llu",
                         (unsigned)component,
                         (unsigned long long)(g_guest_perf_trace.update_end_us -
                                              g_guest_perf_trace.frame_start_us),
                         (unsigned long long)(g_guest_perf_trace.raycast_end_us -
                                              g_guest_perf_trace.raycast_start_us),
                         (unsigned long long)(now_us -
                                              g_guest_perf_trace.frame_start_us));
            }
            g_guest_perf_trace.frame_start_us = 0;
            break;
        default:
            break;
    }
}
#endif

static void rearm_clock_timer(void) {
    uint64_t due, now;
    if (g_host.clock_timer == NULL) return;
    pthread_mutex_lock(&g_clock_timer_lock);
    portENTER_CRITICAL(&g_clock_slots_lock);
    due = pxa_host_clock_slots_next_due(&g_host.clock_slots);
    portEXIT_CRITICAL(&g_clock_slots_lock);
    (void)esp_timer_stop(g_host.clock_timer);
    if (due != 0) {
        now = host_now_us(NULL);
        /* esp_timer is microsecond based. Never recurse/spin on an overdue tick. */
        (void)esp_timer_start_once(g_host.clock_timer, due > now ? due - now : 1u);
    }
    pthread_mutex_unlock(&g_clock_timer_lock);
}

static pxa_status_t host_configure_timer(void *context, pxa_component_t component,
                                        uint32_t period_us) {
    int configured;
    (void)context;
    portENTER_CRITICAL(&g_clock_slots_lock);
    configured = pxa_host_clock_slots_set_us(&g_host.clock_slots,
        (uint8_t)(component % PXA_HOST_CLOCK_SLOT_COUNT), component, period_us,
        host_now_us(NULL));
    portEXIT_CRITICAL(&g_clock_slots_lock);
    if (!configured) return PXA_STATUS_INVALID_ARGUMENT;
    rearm_clock_timer();
    return PXA_STATUS_OK;
}

static const pxa_clock_timing_backend_t host_clock_timing = {
    {1000u, 60000000u, 1u, 1u,
     PXA_CLOCK_TIMING_COALESCED | PXA_CLOCK_TIMING_FOREGROUND},
    NULL, host_configure_timer
};

static pxa_status_t host_set_timer(pxa_component_t component, uint16_t period_ms) {
    if (period_ms != 0 && (period_ms < 16 || period_ms > 1000))
        return PXA_STATUS_INVALID_ARGUMENT;
    return host_configure_timer(NULL, component, (uint32_t)period_ms * 1000u);
}

static pxa_status_t host_clock_control(void *context, pxa_runtime_t *runtime,
                                       pxa_component_t component,
                                       const pxa_message_view_t *message) {
    uint8_t response[PXA_ENVELOPE_SIZE + 12];
    uint8_t payload[12];
    pxa_writer_t writer;
    uint16_t wire_profile = 0;
    uint16_t period_ms;
    uint64_t now_us;
    (void)context;
    if (message->opcode == PXA_CLOCK_LIMITS || message->opcode == PXA_CLOCK_CONFIGURE)
        return pxa_clock_timing_control(runtime, component, message, &host_clock_timing);
    if (message->opcode == PXA_CLOCK_WALL_TIME)
        return pxa_posix_clock_control(runtime, component, message, host_now_us(NULL));
    if (message->opcode == PXA_CLOCK_NOW) {
        pxa_status_t status;
        if (message->request_token == 0 || message->payload.size != 0) {
            return PXA_STATUS_INVALID_ARGUMENT;
        }
        status = pxa_component_wire_profile(runtime, component, &wire_profile);
        if (status != PXA_STATUS_OK) return status;
        if (wire_profile == 1) {
            status = pxa_request_begin_reserved(
                runtime, component, message->request_token,
                PXA_CLOCK_SERVICE_ID, PXA_CLOCK_NOW, 0, sizeof(now_us));
            if (status != PXA_STATUS_OK) return status;
            status = pxa_request_commit(runtime, component,
                                        message->request_token);
            if (status != PXA_STATUS_OK) return status;
            now_us = host_now_us(NULL);
#if PXA_ESP_ACCEPTANCE_PERF
            trace_guest_perf_marker(component, message->request_token, now_us);
#endif
            pxa_write_u64(payload, now_us);
            return pxa_request_complete(runtime, component,
                                        message->request_token, PXA_STATUS_OK,
                                        payload, sizeof(now_us));
        }
        now_us = host_now_us(NULL);
#if PXA_ESP_ACCEPTANCE_PERF
        trace_guest_perf_marker(component, message->request_token, now_us);
#endif
        pxa_write_u32(payload, PXA_STATUS_OK);
        pxa_write_u64(payload + 4, now_us);
        pxa_writer_init(&writer, response, sizeof(response));
        if (pxa_writer_message(&writer, PXA_CLOCK_SERVICE_ID,
                               PXA_CLOCK_NOW_RESULT, message->request_token,
                               payload, sizeof(payload)) != PXA_STATUS_OK) {
            return PXA_STATUS_INTERNAL;
        }
        return pxa_event_post(
            runtime, component, response, writer.size, 0,
            ((uint64_t)PXA_CLOCK_SERVICE_ID << 48) |
                ((uint64_t)PXA_CLOCK_NOW_RESULT << 32) |
                message->request_token);
    }
    if (message->opcode != PXA_CLOCK_SET_PERIOD || message->request_token != 0 ||
        message->payload.size != 2) {
        return PXA_STATUS_INVALID_ARGUMENT;
    }
    period_ms = pxa_read_u16(message->payload.data);
    return host_set_timer(component, period_ms);
}

static void host_runtime_limits_init(pxa_runtime_limits_t *limits,
                                     uint16_t max_components) {
    pxa_runtime_limits_init(limits);
    limits->max_components = max_components;
    limits->max_services = PXA_ESP_HOST_MAX_SERVICES;
}

static void host_log_runtime_usage(void) {
    pxa_runtime_usage_t usage;
    if (g_host.activation.runtime == NULL ||
        pxa_runtime_usage_snapshot(g_host.activation.runtime, &usage) != PXA_STATUS_OK)
        return;
    ESP_LOGI(PXA_ESP_HOST_TAG,
             "Runtime peaks: components=%u requests=%u handles=%u "
             "events=%u event_blocks=%u services=%u",
             (unsigned)usage.peak_components,
             (unsigned)usage.peak_requests,
             (unsigned)usage.peak_handles,
             (unsigned)usage.peak_events,
             (unsigned)usage.peak_event_blocks,
             (unsigned)usage.registered_services);
}

static void host_log_ui_usage(void) {
    pxa_ui_memory_snapshot_t usage;
    pxa_esp_ui_asset_snapshot_t assets;
    if (g_host.activation.services.ui == NULL || g_host.activation.ui_component == PXA_COMPONENT_INVALID ||
        pxa_ui_memory_snapshot(g_host.activation.services.ui, g_host.activation.ui_component, &usage) !=
            PXA_STATUS_OK)
        return;
    pxa_esp_ui_assets_snapshot(&assets);
    ESP_LOGI(PXA_ESP_HOST_TAG,
             "UI peaks: dynamic=%u current=%u assets=%u current_assets=%u "
             "largest_decoded=%u "
             "asset_count=%u referenced=%u hits=%u misses=%u "
             "evictions=%u nodes=%u canvases=%u surfaces=%u",
             (unsigned)usage.peak_bytes,
             (unsigned)usage.current_bytes,
             (unsigned)assets.peak_bytes,
             (unsigned)assets.current_bytes,
             (unsigned)assets.largest_decoded_bytes,
             (unsigned)assets.asset_count,
             (unsigned)assets.referenced_assets,
             (unsigned)assets.cache_hits,
             (unsigned)assets.cache_misses,
             (unsigned)assets.evictions,
             (unsigned)usage.node_count,
             (unsigned)usage.canvas_count,
             (unsigned)usage.surface_count);
}

static void host_log_wamr_usage(void) {
    pxa_wamr_memory_snapshot_t usage;
    if (g_host.engine == NULL ||
        pxa_wamr_engine_memory_snapshot(g_host.engine, &usage) !=
            PXA_STATUS_OK)
        return;
    ESP_LOGI(PXA_ESP_HOST_TAG,
             "WAMR dynamic: peak=%u current=%u linear=%llu linear_peak=%llu artifact=%llu events=%llu",
             (unsigned)usage.peak_bytes, (unsigned)usage.current_bytes,
             (unsigned long long)usage.linear_current_bytes,
             (unsigned long long)usage.linear_peak_bytes,
             (unsigned long long)usage.artifact_buffer_bytes,
             (unsigned long long)usage.event_buffer_bytes);
}

static void host_log_audio_usage(void) {
    pxa_esp_audio_snapshot_t usage;
    pxa_esp_audio_snapshot(&usage);
    ESP_LOGI(PXA_ESP_HOST_TAG,
             "Audio: active=%u queued=%u/%u peak_queued=%u submitted=%u "
             "rendered=%u tones=%u/%u tone_drop=%u voice_exhaust=%u "
             "queue_full=%u stale=%u rejected=%u "
             "assets=%u/%u asset_fail=%u storage=%u stack=%u",
             (unsigned)usage.active_sessions, (unsigned)usage.queued_frames,
             (unsigned)usage.queue_capacity,
             (unsigned)usage.peak_queued_frames,
             (unsigned)usage.submitted_frames,
             (unsigned)usage.rendered_frames,
             (unsigned)usage.tone_commands,
             (unsigned)usage.tone_frames,
             (unsigned)usage.tone_dropped_commands,
             (unsigned)usage.voice_exhaustions,
             (unsigned)usage.queue_full_frames,
             (unsigned)usage.stale_frames,
             (unsigned)usage.sink_rejected_frames,
             (unsigned)usage.asset_play_commands,
             (unsigned)usage.asset_control_commands,
             (unsigned)usage.asset_command_failures,
             (unsigned)usage.queue_storage_bytes,
             (unsigned)usage.task_stack_bytes);
}

static void host_log_net_usage(void) {
    pxa_esp_net_snapshot_t usage;
    pxa_esp_net_snapshot(&usage);
    if (usage.slot_storage_bytes == 0) return;
    ESP_LOGI(PXA_ESP_HOST_TAG,
             "Network: active=%u peak_active=%u started=%u completed=%u "
             "cancelled=%u timed_out=%u queue_full=%u bytes=%u "
             "peak_response=%u slot_storage=%u",
             (unsigned)usage.active_slots,
             (unsigned)usage.peak_active_slots,
             (unsigned)usage.started_requests,
             (unsigned)usage.completed_requests,
             (unsigned)usage.cancelled_requests,
             (unsigned)usage.timed_out_requests,
             (unsigned)usage.queue_full_requests,
             (unsigned)usage.response_bytes,
             (unsigned)usage.peak_response_bytes,
             (unsigned)usage.slot_storage_bytes);
}

static void host_log_activation_memory_usage(void) {
    pxa_host_activation_memory_snapshot_t usage;
    pxa_host_activation_arena_snapshot(&g_host.activation.activation_memory, &usage);
    if (usage.block_count == 0) return;
    ESP_LOGI(PXA_ESP_HOST_TAG,
             "Activation memory: workspaces=%u blocks=%u used=%u reserved=%u "
             "peak_used=%u peak_reserved=%u",
             (unsigned)usage.workspace_count, (unsigned)usage.block_count,
             (unsigned)usage.used_bytes, (unsigned)usage.reserved_bytes,
             (unsigned)usage.peak_used_bytes,
             (unsigned)usage.peak_reserved_bytes);
}

static pxa_status_t acquire_ui_image(pxa_component_t component, pxa_handle64_t handle, pxa_asset_object_t **output, void *context) {
    (void)context;
    return pxa_assets_acquire_handle(g_host.activation.runtime,component,
        handle,PXA_ASSET_IMAGE,output);
}

static pxa_status_t prepare_start(void *context, pxa_component_t component,
                                  uint64_t instance_id, uint8_t kind);
typedef struct {
    unsigned references;
    SemaphoreHandle_t complete;
    pxa_status_t status;
    char from[PXA_HOST_COMMAND_MAX_IDENTITY_BYTES],to[PXA_HOST_COMMAND_MAX_IDENTITY_BYTES];
} pxa_move_data_job_t;
static void move_data_release(pxa_move_data_job_t *job) {
    if(__atomic_sub_fetch(&job->references,1u,__ATOMIC_ACQ_REL)==0) {
        vSemaphoreDelete(job->complete);free(job);
    }
}
static void move_data_complete(pxa_move_data_job_t *job) {
    /* Both callback and native-main-loop games are serialized by this owner. */
    if(g_host.activation.active_identity[0] || g_host.graceful_stop_active ||
       g_host.deferred_launch_identity[0] || pxa_esp_ime_active())job->status=PXA_STATUS_BAD_STATE;
    else job->status=pxa_esp_package_store_move_data(job->from,job->to);
    xSemaphoreGive(job->complete);move_data_release(job);
}

typedef struct pxa_native_file pxa_native_file_t;
EXT_RAM_BSS_ATTR static pxa_native_file_t *g_native_file;

typedef struct {
    pxa_esp_move_approval_t approval;
    uint32_t prompt_id;
} pxa_native_move_t;
EXT_RAM_BSS_ATTR static pxa_native_move_t *g_native_move;
static void native_move_cancel(void) {
    pxa_native_move_t *move=g_native_move;if(!move)return;
    g_native_move=NULL;
    pxa_esp_ui_shell_dismiss_install_prompt(move->prompt_id);
    pxa_esp_surface_runtime_modal_leave();free(move);
}
static __attribute__((noinline)) void native_move_prepare_kind(const char *identity,bool resources_only) {
    if(g_host.cooperative_active)return;
    const bool zh=pxa_esp_host_locale_is_chinese();
    /* This command can arrive while a native game cooperates. Reject before
     * allocating/inspecting anything, leaving its already tight stack alone. */
    if(g_native_move || g_native_file || g_store_install || g_store_result.prompt_id || g_store_uninstall.prompt_id || g_host.activation.active_identity[0] ||
       g_host.graceful_stop_active || g_host.deferred_launch_identity[0] || pxa_esp_ime_active()) {
        ESP_LOGW(PXA_ESP_HOST_TAG,"Placement busy: move=%u file=%u store=%u result=%u uninstall=%u active=%u stopping=%u deferred=%u ime=%u",
            !!g_native_move,!!g_native_file,!!g_store_install,!!g_store_result.prompt_id,!!g_store_uninstall.prompt_id,
            !!g_host.activation.active_identity[0],!!g_host.graceful_stop_active,!!g_host.deferred_launch_identity[0],pxa_esp_ime_active());
        pxa_esp_ui_shell_post_toast(zh?"请先关闭正在运行的应用":"Close the running app first",2500);return;
    }
    pxa_native_move_t *move=heap_caps_calloc(1,sizeof(*move),MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
    if(!move) {pxa_esp_ui_shell_post_toast(zh?"内存不足":"Not enough memory",2500);return;}
    pxa_status_t status=resources_only?pxa_esp_package_store_prepare_move_resources(identity,&move->approval):
        pxa_esp_package_store_prepare_move(identity,&move->approval);
    if(status!=PXA_STATUS_OK) {
        ESP_LOGW(PXA_ESP_HOST_TAG,"Placement preview failed: resources=%u status=%ld",resources_only,(long)status);
        free(move);pxa_esp_ui_shell_post_toast(status==PXA_STATUS_UNSUPPORTED?
            (zh?"此应用尚不支持移动":"This app cannot be moved yet"):
            (zh?"没有可用的目标存储，或应用状态已变化":"No available destination, or app state changed"),3000);return;
    }
    pxa_esp_ui_install_prompt_t *prompt=heap_caps_calloc(1,sizeof(*prompt),MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
    if(!prompt) {free(move);pxa_esp_ui_shell_post_toast(zh?"内存不足":"Not enough memory",2500);return;}
    move->prompt_id=++g_host.next_permission_prompt_id;
    if(!move->prompt_id)move->prompt_id=++g_host.next_permission_prompt_id;
    prompt->prompt_id=move->prompt_id;prompt->move=1;prompt->resources_only=resources_only;
    prompt->legacy_upgrade=move->approval.legacy_upgrade;
    prompt->count=(uint8_t)move->approval.count;
    copy_utf8_c_string(prompt->app_name,sizeof(prompt->app_name),move->approval.name);
    copy_utf8_c_string(prompt->current_volume,sizeof(prompt->current_volume),move->approval.current_volume);
    copy_utf8_c_string(prompt->retained_media_volume,sizeof(prompt->retained_media_volume),move->approval.media_volume);
    for(size_t i=0;i<move->approval.count;++i) {
        copy_utf8_c_string(prompt->volumes[i].name,sizeof(prompt->volumes[i].name),move->approval.choices[i].volume.name);
        pxa_esp_install_volume_capacity(&prompt->volumes[i],&move->approval.choices[i].volume);
        prompt->volumes[i].required_bytes=move->approval.choices[i].estimate.volumes[0].bytes;
        if(resources_only) {
            prompt->volumes[i].required_bytes=0;
            for(uint8_t n=0;n<move->approval.choices[i].estimate.volume_count;++n)
                if(move->approval.choices[i].estimate.volumes[n].mount_epoch==move->approval.choices[i].volume.mount_epoch)
                    prompt->volumes[i].required_bytes=move->approval.choices[i].estimate.volumes[n].bytes;
        }
    }
    pxa_host_package_metadata_t *metadata=heap_caps_calloc(1,sizeof(*metadata),MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
    if(metadata) {
        if(pxa_esp_host_resolve_package_metadata(identity,g_host.locale,metadata) && metadata->name[0])
            copy_utf8_c_string(prompt->app_name,sizeof(prompt->app_name),metadata->name);
        free(metadata);
    }
    copy_utf8_c_string(move->approval.name,sizeof(move->approval.name),prompt->app_name);
    g_native_move=move;pxa_esp_surface_runtime_modal_enter();
    ESP_LOGI(PXA_ESP_HOST_TAG,"Placement ready: resources=%u choices=%u prompt=%lu",resources_only,
        (unsigned)prompt->count,(unsigned long)prompt->prompt_id);
    if(!pxa_esp_ui_shell_post_install_prompt(prompt))native_move_cancel();
    free(prompt);
}
static void native_move_prepare(const char *identity) {native_move_prepare_kind(identity,false);}
static void native_resources_prepare(const char *identity) {native_move_prepare_kind(identity,true);}
static void native_move_decide(bool approved,uint8_t encoded_choice) {
    pxa_native_move_t *move=g_native_move;if(!move)return;
    const size_t choice=encoded_choice?(size_t)(encoded_choice-1):0;
    if(!approved || choice>=move->approval.count || g_host.activation.active_identity[0] || pxa_esp_ime_active()) {
        native_move_cancel();return;
    }
    /* The progress notice replaces the selection dialog on the UI thread.
     * Separate async dismissal can run after it and close the new busy UI. */
    pxa_status_t status=PXA_STATUS_RESOURCE_LIMIT;
    if(pxa_esp_ui_shell_post_move_progress_kind(move->prompt_id,move->approval.name,move->approval.resources_only))
        status=pxa_esp_package_store_commit_move(&move->approval,choice,NULL,NULL);
    pxa_esp_surface_runtime_modal_leave();g_native_move=NULL;
    pxa_esp_ui_shell_post_move_result(move->prompt_id,status);
    free(move);
    /* Public facade refreshes both the launcher bridge and app manager after
     * all catalog/volume locks have been released. */
    pxa_host_notify_catalog_changed();
}

#include "pxa_host_file_install.inc"
#include "pxa_host_management.inc"

static pxa_status_t host_cooperate(void *context, pxa_component_t component,
                                   uint64_t deadline_us);

static void stop_guest_watchdog(void) {
    portENTER_CRITICAL(&g_wamr_watchdog_lock);
    g_host.watchdog_enabled = 0;
    uint8_t running = g_host.watchdog_in_flight;
    portEXIT_CRITICAL(&g_wamr_watchdog_lock);
    (void)esp_timer_stop(g_host.watchdog_timer);
    /* A disarmed ESP timer may still have a callback borrowing the engine. */
    while (running) {
        vTaskDelay(1);
        portENTER_CRITICAL(&g_wamr_watchdog_lock);
        running = g_host.watchdog_in_flight;
        portEXIT_CRITICAL(&g_wamr_watchdog_lock);
    }
}

static pxa_status_t start_guest_timers(void) {
    if (esp_timer_start_periodic(g_host.maintenance_timer,
                                 PXA_ESP_HOST_LIFECYCLE_PERIOD_US) != ESP_OK)
        return PXA_STATUS_UNAVAILABLE;
    portENTER_CRITICAL(&g_wamr_watchdog_lock);
    g_host.watchdog_enabled = 1;
    portEXIT_CRITICAL(&g_wamr_watchdog_lock);
    if (esp_timer_start_periodic(g_host.watchdog_timer,
                                 PXA_ESP_HOST_WATCHDOG_PERIOD_US) == ESP_OK)
        return PXA_STATUS_OK;
    stop_guest_watchdog();
    (void)esp_timer_stop(g_host.maintenance_timer);
    return PXA_STATUS_UNAVAILABLE;
}

#ifdef CONFIG_PXA_NATIVE_EMULATOR_PROBE
static pxa_status_t native_emulator_control(void *context, pxa_runtime_t *runtime,
    pxa_component_t component, const pxa_message_view_t *message) {
    (void)context;
    return pxa_esp_native_emulator_open(runtime, component, message,
        g_host.activation.active_identity, g_host.activation.active_package_root);
}
#endif

static pxa_status_t reset_runtime(uint16_t max_components) {
    pxa_runtime_limits_t limits;
    pxa_service_ops_t operations;
    pxa_status_t status;
    size_t workspace_size;

    if (max_components == 0) return PXA_STATUS_INVALID_ARGUMENT;
    host_runtime_limits_init(&limits, max_components);
    workspace_size = pxa_runtime_workspace_size(&limits);
    if (workspace_size == 0) return PXA_STATUS_INVALID_ARGUMENT;
    if (g_host.activation.runtime != NULL) pxa_runtime_deinit(g_host.activation.runtime);
    g_host.activation.runtime = NULL;
    if (g_host.engine != NULL)
        pxa_wamr_engine_set_runtime(g_host.engine, NULL);
    free(g_host.runtime_workspace);
    g_host.runtime_workspace = esp_alloc(workspace_size);
    if (g_host.runtime_workspace == NULL) return PXA_STATUS_RESOURCE_LIMIT;
    status = pxa_runtime_init(g_host.runtime_workspace, workspace_size, &limits,
                              &g_host.activation.runtime);
    if (status != PXA_STATUS_OK) goto failed;

    memset(&operations, 0, sizeof(operations));
    operations.struct_size = sizeof(operations);
    operations.service_id = PXA_CLOCK_SERVICE_ID;
    operations.major = PXA_CLOCK_SERVICE_MAJOR;
    operations.minor = PXA_CLOCK_SERVICE_MINOR;
    operations.features = PXA_CLOCK_FEATURE_TIMING;
    operations.control = host_clock_control;
    status = pxa_service_register(g_host.activation.runtime, &operations);
    if (status != PXA_STATUS_OK) goto failed;

    memset(&operations, 0, sizeof(operations));
    operations.struct_size = sizeof(operations);
    operations.service_id = PXA_HOST_SYSTEM_SERVICE_ID;
    operations.major = PXA_HOST_SYSTEM_SERVICE_MAJOR;
    operations.minor = PXA_HOST_SYSTEM_SERVICE_MINOR;
    operations.control = host_system_control;
    status = pxa_service_register(g_host.activation.runtime, &operations);
    if (status != PXA_STATUS_OK) goto failed;

    memset(&operations, 0, sizeof(operations));
    operations.struct_size = sizeof(operations);
    operations.service_id = PXA_STORE_INSTALL_SERVICE_ID;
    operations.major = PXA_STORE_INSTALL_SERVICE_MAJOR;
    operations.minor = PXA_STORE_INSTALL_SERVICE_MINOR;
    operations.features = PXA_STORE_CAP_RESOURCE_INSTALL | PXA_STORE_CAP_VOLUME_PLACEMENT | PXA_STORE_CAP_INDEXED_CONTAINER;
    operations.control = host_store_install_control;
    status = pxa_service_register(g_host.activation.runtime, &operations);
    if (status != PXA_STATUS_OK) goto failed;

#ifdef CONFIG_PXA_NATIVE_EMULATOR_PROBE
    operations = (pxa_service_ops_t){
        .struct_size = sizeof(operations),
        .service_id = PXA_NATIVE_EMULATOR_SERVICE,
        .major = PXA_NATIVE_EMULATOR_ABI,
        .control = native_emulator_control,
    };
    status = pxa_service_register(g_host.activation.runtime, &operations);
    if (status != PXA_STATUS_OK) goto failed;
#endif

    if (g_host.engine != NULL) {
        pxa_wamr_engine_set_runtime(g_host.engine, g_host.activation.runtime);
    }
    return PXA_STATUS_OK;

failed:
    if (g_host.activation.runtime != NULL)
        pxa_runtime_deinit(g_host.activation.runtime);
    g_host.activation.runtime = NULL;
    free(g_host.runtime_workspace);
    g_host.runtime_workspace = NULL;
    return status;
}

static pxa_status_t initialize_engine(uint16_t max_components) {
    pxa_wamr_engine_config_t config;
    size_t workspace_size;
    pxa_status_t status;
    if (max_components == 0 || g_host.activation.runtime == NULL) {
        return PXA_STATUS_INVALID_ARGUMENT;
    }
    if (g_host.engine != NULL) {
        (void)esp_timer_stop(g_host.maintenance_timer);
        stop_guest_watchdog();
        pxa_wamr_engine_set_runtime(g_host.engine, NULL);
        pxa_wamr_engine_deinit(g_host.engine);
        g_host.engine = NULL;
    }
    free(g_host.engine_workspace);
    g_host.engine_workspace = NULL;
    memset(&config, 0, sizeof(config));
    config.struct_size = sizeof(config);
    config.open_artifact = pxa_wamr_open_artifact_file;
    config.now_us = host_now_us;
    config.prepare_start = prepare_start;
    config.cooperate = host_cooperate;
    config.call_timeout_us = (uint64_t)CONFIG_PXA_CALL_TIMEOUT_MS * 1000u;
    config.guest_stack_size = CONFIG_PXA_GUEST_STACK_SIZE;
    config.host_managed_heap_size = CONFIG_PXA_HOST_MANAGED_HEAP_SIZE;
    config.max_components = max_components;
#ifdef CONFIG_PXA_WASI_LIBC
    config.wasi_enabled = 1;
#endif
    config.max_module_bytes = 0;
    config.synchronization_context = &g_wamr_watchdog_lock;
    config.enter_critical = enter_wamr_watchdog_critical;
    config.leave_critical = leave_wamr_watchdog_critical;
    config.allocate_artifact = esp_artifact_alloc;
    config.release_artifact = esp_artifact_free;
    config.allocate_runtime = esp_wamr_alloc;
    config.reallocate_runtime = esp_wamr_realloc;
    config.release_runtime = esp_wamr_free;
    workspace_size = pxa_wamr_engine_workspace_size(&config);
    if (workspace_size == 0) return PXA_STATUS_INVALID_ARGUMENT;
    g_host.engine_workspace = esp_alloc(workspace_size);
    if (g_host.engine_workspace == NULL) return PXA_STATUS_RESOURCE_LIMIT;
    status = pxa_wamr_engine_init(g_host.engine_workspace, workspace_size,
                                  &config, &g_host.engine,
                                  &g_host.engine_ops);
    if (status != PXA_STATUS_OK) {
        free(g_host.engine_workspace);
        g_host.engine_workspace = NULL;
        return status;
    }
    pxa_wamr_engine_set_runtime(g_host.engine, g_host.activation.runtime);
    return start_guest_timers();
}

/* --- sensor/audio providers --------------------------------------------- */

/* Only the runtime task touches subscriptions. Publish a deadline under
 * the clock lock, never an activation workspace pointer to the timer. */
static uint8_t g_sensor_active;

static void schedule_sensor_poll(int active) {
    if (g_sensor_active == !!active) return;
    g_sensor_active = !!active;
    const uint64_t now = host_now_us(NULL);
    portENTER_CRITICAL(&g_clock_slots_lock);
    pxa_host_clock_set_sensor(&g_host.clock_slots, active, now);
    portEXIT_CRITICAL(&g_clock_slots_lock);
    rearm_clock_timer();
}

static void poll_sensors(void) {
    pxa_sensor_service_t *sensor = g_host.activation.services.sensor;
    int active = sensor && pxa_sensor_has_active_subscriptions(sensor);
    if (active) {
        pxa_component_t affected[8];
        size_t count = 0;
        (void)pxa_sensor_poll(sensor, host_now_us(NULL), affected, 8, &count);
    }
#if PXA_ENABLE_PERIPHERALS
    pxa_peripherals_service_poll(g_host.activation.services.peripherals);
    active |= pxa_peripherals_service_pending(g_host.activation.services.peripherals);
#endif
    schedule_sensor_poll(active);
}

/* --- services ----------------------------------------------------------- */

static void destroy_services(void) {
    schedule_sensor_poll(0);
    pxa_esp_services_destroy(&g_host.activation.services);
    g_host.activation.ui_component = PXA_COMPONENT_INVALID;
}

/* --- engine artifacts ---------------------------------------------------- */

/* --- app start/stop ------------------------------------------------------ */

static void prepare_store_install_commit(pxa_esp_store_job_t *job) {
    if(job!=g_store_install || !job)return;
    if(!job->approved || __atomic_load_n(&job->cancelled,__ATOMIC_ACQUIRE) ||
        !g_host.activation.runtime || job->instance_id!=g_host.activation.active_instance_id ||
        !pxa_request_is_active(g_host.activation.runtime,job->component,job->request_token) ||
        g_host.graceful_stop_active) {
        __atomic_store_n(&job->cancelled,1u,__ATOMIC_RELEASE);
        xTaskNotifyGive(job->worker);return;
    }
    if(job->separate==1 || strcmp(job->preview.id,g_host.activation.active_identity)) {
        xTaskNotifyGive(job->worker);return;
    }
    /* Download and consent are complete. The native worker now owns this
     * transaction; stopping its old Guest must not cancel the self-update. */
    job->self_update=1;job->commit_waiting=1;
    ESP_LOGI(PXA_ESP_HOST_TAG,"Store self-update: retiring %s before commit",job->preview.id);
    begin_graceful_stop(PXA_STOP_REPLACED,0,1200);
}

static void resume_store_install_after_stop(uint64_t instance,pxa_stop_reason_t reason) {
    pxa_esp_store_job_t *job=g_store_install;
    if(!job || !job->commit_waiting || job->instance_id!=instance)return;
    job->commit_waiting=0;
    if(!job->self_update || reason!=PXA_STOP_REPLACED || g_host.retired_storage)
        __atomic_store_n(&job->cancelled,1u,__ATOMIC_RELEASE);
    xTaskNotifyGive(job->worker);
}

static void stop_active(pxa_stop_reason_t reason) {
    const uint64_t stop_started = host_now_us(NULL);
    pxa_esp_host_public_state_t public_state;
    char stopped_identity[PXA_ESP_HOST_MAX_APP_ID];
    const uint64_t stopped_instance=g_host.activation.active_instance_id;
    if (g_host.engine != NULL) (void)esp_timer_stop(g_host.maintenance_timer);
    pxa_esp_ime_suspend();
    pxa_esp_ime_stop();
    /* A guest can fault while it is being replaced or shut down. Keep that
     * request, so advance_graceful_stop() still finishes it: otherwise the
     * next app never starts, or the shutdown never completes. */
    if (reason != PXA_STOP_FAULT) {
        g_host.graceful_stop_active = 0;
        g_host.deferred_launch_identity[0] = '\0';
    }
    public_state_snapshot(&public_state);
    snprintf(stopped_identity, sizeof(stopped_identity), "%s",
             g_host.activation.active_identity);
    if (g_store_install != NULL &&
        g_store_install->instance_id == g_host.activation.active_instance_id &&
        !(g_store_install->self_update && g_store_install->commit_waiting &&
          reason==PXA_STOP_REPLACED))
        __atomic_store_n(&g_store_install->cancelled, 1u, __ATOMIC_RELEASE);
    if (g_store_install != NULL && g_store_install->prompt_id != 0) {
        pxa_esp_ui_shell_dismiss_install_prompt(g_store_install->prompt_id);
        pxa_esp_surface_runtime_modal_leave();
        g_store_install->prompt_id = 0;
        g_store_install->approved = 0;
        xTaskNotifyGive(g_store_install->worker);
    }
    if (g_store_install != NULL && g_store_install->separate &&
        g_store_install->ready) {
        g_store_install->ready = 0;
        g_store_install->approved = 0;
        xTaskNotifyGive(g_store_install->worker);
    }
    if (g_store_uninstall.prompt_id != 0) {
        pxa_esp_ui_shell_dismiss_permission_prompt(g_store_uninstall.prompt_id);
        pxa_esp_surface_runtime_modal_leave();
        if (g_host.activation.runtime != NULL)
            (void)pxa_request_cancel(g_host.activation.runtime,
                                     g_store_uninstall.component,
                                     g_store_uninstall.request_token);
        memset(&g_store_uninstall, 0, sizeof(g_store_uninstall));
    }
    if (g_store_result.prompt_id != 0) {
        pxa_esp_ui_shell_dismiss_store_result(g_store_result.prompt_id);
        pxa_esp_surface_runtime_modal_leave();
        memset(&g_store_result, 0, sizeof(g_store_result));
    }
    unpublish_active_state();
    portENTER_CRITICAL(&g_process_state_lock);
    g_host.ui_foreground_requested = 0;
    portEXIT_CRITICAL(&g_process_state_lock);
    g_host.lifecycle_effective = 0;
    release_window_orientation();
    g_host.lifecycle_delivered = 2;
    dismiss_runtime_permission_prompt();
    dismiss_unresponsive_prompt();
    host_log_ui_usage();
    host_log_audio_usage();
    host_log_net_usage();
    if (g_host.activation.coordinator != NULL) {
        pxa_activation_deactivate_all(g_host.activation.coordinator, reason);
    }
    const uint64_t stop_components_done = host_now_us(NULL);
    g_host.activation.coordinator = NULL;
    g_host.activation.coordinator_workspace = NULL;
    g_host.activation.plan_workspace = NULL;
    g_host.activation.services.window_workspace = NULL;
    g_host.activation.services.window = NULL;
    pxa_lvgl_ui_reset(g_host.ui_adapter);
    pxa_esp_ui_assets_clear();
    const uint64_t stop_ui_done = host_now_us(NULL);
    g_host.activation.active_manifest = NULL;
    g_host.activation.active_package_root[0] = '\0';
    g_host.activation.manifest_workspace_keep = NULL;
    g_host.activation.encoded_keep = NULL;
    g_host.activation.active_component = PXA_COMPONENT_INVALID;
    g_host.activation.active_instance_id = 0;
    g_host.activation.package_instance_id = 0;
    clear_pointer_mailbox();
    g_host.activation.active_component_count = 0;
    g_host.activation.active_component_capacity = 0;
    g_host.activation.active_components = NULL;
    g_host.activation.active_jobs = NULL;
    g_host.activation.job_stop_at_ms = NULL;
    g_host.activation.job_force_stop_at_ms = NULL;
    g_host.activation.active_work = NULL;
    g_host.activation.work_result = NULL;
    g_host.activation.activating_job_slot = -1;
    g_host.activation.active_identity[0] = '\0';
    g_host.activation.active_name[0] = '\0';
    portENTER_CRITICAL(&g_clock_slots_lock);
    pxa_host_clock_slots_cancel_all(&g_host.clock_slots);
    portEXIT_CRITICAL(&g_clock_slots_lock);
    rearm_clock_timer();
    host_log_runtime_usage();
    host_log_wamr_usage();
    host_log_activation_memory_usage();
    if (g_host.engine != NULL) {
        stop_guest_watchdog();
        dismiss_unresponsive_prompt();
        pxa_wamr_engine_set_runtime(g_host.engine, NULL);
        pxa_wamr_engine_deinit(g_host.engine);
        g_host.engine = NULL;
    }
    if (g_host.activation.runtime != NULL) {
        pxa_runtime_deinit(g_host.activation.runtime);
        g_host.activation.runtime = NULL;
    }
    pxa_esp_ime_release();
    g_host.ime_only_runtime = 0;
    /* Stop queued/decoding music before waiting for its catalog leases. The
     * lazy mixer was allocated alongside the guest; retaining it can split
     * the free PSRAM needed by the next guest's pinned linear memory/AOT. */
    pxa_esp_audio_deinitialize();
    destroy_services();
    const uint64_t stop_services_done = host_now_us(NULL);
    /* A snapshot first created by a running guest can also pin a hole in
     * PSRAM. Reload the next identity's persisted grants when needed. */
    pxa_esp_permission_store_release_cache();
    /* A scanout lease can outlive the application, especially with the screen
     * off. Keep its allocator generation, but do not wait for display resume. */
    (void)pxa_esp_resource_memory_end();
    pxa_esp_net_reset_requests();
    if(g_host.activation.app_storage) {
        pxa_status_t closed=pxa_esp_app_storage_close(&g_host.activation.app_storage);
        if(g_host.activation.app_storage) {
            /* A failed unmount must keep the block-device owner alive. New
             * activation retries this retirement before opening any session. */
            g_host.retired_storage=g_host.activation.app_storage;
            g_host.activation.app_storage=NULL;
            ESP_LOGW(PXA_ESP_HOST_TAG,"Private storage retirement deferred: %ld",(long)closed);
        }
    }
    free(g_host.engine_workspace);
    g_host.engine_workspace = NULL;
    free(g_host.runtime_workspace);
    g_host.runtime_workspace = NULL;
    activation_memory_release_all();
    activation_state_reset();
    resume_store_install_after_stop(stopped_instance,reason);
    /* The system can rebuild the launcher immediately on STOPPED. Publish
     * only after releasing the guest heap/code and activation allocations:
     * otherwise long-lived decoded icons can fragment the next app's PSRAM. */
    if (public_state.main_active)
        notify_runtime_event(PXA_HOST_RUNTIME_STOPPED, stopped_identity,
                             public_state.main_instance_id, reason);
    if (public_state.main_active)
        ESP_LOGI(PXA_ESP_HOST_TAG,
            "Stop timing: id=%s components_us=%llu ui_us=%llu services_us=%llu storage_us=%llu total_us=%llu",
            stopped_identity,
            (unsigned long long)(stop_components_done-stop_started),
            (unsigned long long)(stop_ui_done-stop_components_done),
            (unsigned long long)(stop_services_done-stop_ui_done),
            (unsigned long long)(host_now_us(NULL)-stop_services_done),
            (unsigned long long)(host_now_us(NULL)-stop_started));
}

/* Shared by activation and the read-only PXADB runtime inventory. */
static void host_service_capabilities(pxa_package_activation_profile_t *capabilities,
    pxa_package_service_capability_t *service_capabilities, uint64_t fs_features,
    uint32_t execution_models) {
    size_t index;
    memset(capabilities, 0, sizeof(*capabilities));
    {
#define HOST_SERVICE_VERSION(name) \
    { PXA_##name##_SERVICE_ID, \
      { PXA_##name##_SERVICE_MAJOR, PXA_##name##_SERVICE_MINOR }, 0 }
        static const pxa_package_service_capability_t registered_versions[] = {
            HOST_SERVICE_VERSION(CORE),
            HOST_SERVICE_VERSION(WINDOW),
            HOST_SERVICE_VERSION(UI),
            HOST_SERVICE_VERSION(CLOCK),
            HOST_SERVICE_VERSION(FS),
            HOST_SERVICE_VERSION(STORAGE),
            HOST_SERVICE_VERSION(IPC),
            HOST_SERVICE_VERSION(SENSOR),
            HOST_SERVICE_VERSION(HAPTICS),
            HOST_SERVICE_VERSION(VIDEO),
            HOST_SERVICE_VERSION(NET),
            HOST_SERVICE_VERSION(AUDIO),
            HOST_SERVICE_VERSION(PERMISSION),
            HOST_SERVICE_VERSION(WORK),
            HOST_SERVICE_VERSION(SURFACE),
            HOST_SERVICE_VERSION(GAME_RENDER),
            HOST_SERVICE_VERSION(ASSETS),
            HOST_SERVICE_VERSION(LOG),
#ifdef CONFIG_PXA_WASI_LIBC
            HOST_SERVICE_VERSION(WASI),
#endif
            HOST_SERVICE_VERSION(DEVICE),
            HOST_SERVICE_VERSION(HOST_SYSTEM),
            HOST_SERVICE_VERSION(STORE_INSTALL),
            {PXA_IME_SERVICE_ID,{0,1},PXA_IME_FEATURE_ALL},
        };
#undef HOST_SERVICE_VERSION
        memcpy(service_capabilities, registered_versions,
               sizeof(registered_versions));
        capabilities->core_version.major = PXA_CORE_VERSION_MAJOR;
        capabilities->core_version.minor = PXA_CORE_VERSION_MINOR;
        capabilities->execution_models = execution_models;
        capabilities->services = service_capabilities;
        capabilities->service_count =
            (uint16_t)(sizeof(registered_versions) /
                       sizeof(registered_versions[0]));
#if PXA_GUEST_BLUETOOTH
        const pxa_bluetooth_backend_t *bt = pxa_esp_bluetooth_backend();
        if (bt) {
            service_capabilities[capabilities->service_count++] = (pxa_package_service_capability_t){
                PXA_BLUETOOTH_SERVICE_ID,
                {PXA_BLUETOOTH_SERVICE_MAJOR, PXA_BLUETOOTH_SERVICE_MINOR}, bt->capabilities};
        }
#endif
        for (index = 0; index < capabilities->service_count; ++index) {
#ifdef CONFIG_PXA_WASI_LIBC
            if (service_capabilities[index].service == PXA_WASI_SERVICE_ID) {
                service_capabilities[index].features =
                    PXA_WASI_FEATURE_CLOCKS | PXA_WASI_FEATURE_RANDOM;
            }
#endif
            if (service_capabilities[index].service == PXA_STORE_INSTALL_SERVICE_ID)
                service_capabilities[index].features = PXA_STORE_CAP_RESOURCE_INSTALL | PXA_STORE_CAP_VOLUME_PLACEMENT | PXA_STORE_CAP_INDEXED_CONTAINER;
            if (service_capabilities[index].service == PXA_CLOCK_SERVICE_ID)
                service_capabilities[index].features = PXA_CLOCK_FEATURE_TIMING;
            if (service_capabilities[index].service == PXA_ASSETS_SERVICE_ID)
                service_capabilities[index].features = PXA_ASSETS_FEATURE_IMAGE_DECODE |
                    PXA_ASSETS_FEATURE_IMAGE_FRAMES | PXA_ASSETS_FEATURE_LARGE_IMAGES |
                    PXA_ASSETS_FEATURE_IMAGE_INPUT_LIMITS;
            if (service_capabilities[index].service == PXA_FS_SERVICE_ID)
                service_capabilities[index].features = fs_features;
            if (service_capabilities[index].service == PXA_GAME_RENDER_SERVICE_ID)
                service_capabilities[index].features =
                    PXA_GAME_RENDER_FEATURE_ASSET_BINDINGS |
                    PXA_GAME_RENDER_FEATURE_BORROWED_INDEXED_BLIT;
            if (service_capabilities[index].service == PXA_UI_SERVICE_ID) {
                service_capabilities[index].features =
                    PXA_UI_FEATURE_CANVAS | PXA_UI_FEATURE_VIRTUAL_LIST |
        PXA_UI_FEATURE_GRID |
                    PXA_UI_FEATURE_RGB565_BITMAP |
                    PXA_UI_FEATURE_CONTROLLER_INPUT | PXA_UI_FEATURE_CONTROLLER_AXES |
                    PXA_UI_FEATURE_CANVAS_STREAM_IO |
                    PXA_UI_FEATURE_TEXT_INPUT_CONTROL | PXA_UI_FEATURE_DYNAMIC_TEXT |
                    PXA_UI_FEATURE_PASSWORD_INPUT | PXA_UI_FEATURE_FONT_GLYPH | PXA_UI_FEATURE_IMAGE_SAMPLING;
#if defined(CONFIG_LV_USE_FREETYPE) && CONFIG_LV_USE_FREETYPE
                service_capabilities[index].features |= PXA_UI_FEATURE_SIZED_TEXT;
#endif
            }
        }
    }
}

bool pxa_esp_host_runtime_info(pxa_host_runtime_info_t *info) {
    if (!info || !g_host.initialized) return false;
    memset(info,0,sizeof(*info));
    _Static_assert(PXA_ESP_HOST_MAX_SERVICES <= PXA_HOST_RUNTIME_SERVICES_MAX,
                   "Runtime inventory must fit every activation service");
    /* This Host always configures now_us + cooperate for a future engine.
     * Inventory must not dereference the runtime task's lazily owned engine:
     * Home tears it down, concurrently with read-only PXADB queries. */
    host_service_capabilities(&info->activation,info->services,0,PXA_EXECUTION_MODEL_MAIN_LOOP);
    info->host.target=(pxa_bytes_t){(const uint8_t *)PXA_ESP_HOST_TARGET,sizeof(PXA_ESP_HOST_TARGET)-1};
    info->host.engine=(pxa_bytes_t){(const uint8_t *)"wamr",4};
    info->host.engine_abi=(pxa_bytes_t){(const uint8_t *)PXSYS_WAMR_ENGINE_ABI,sizeof(PXSYS_WAMR_ENGINE_ABI)-1};
    info->host.memory_model=PXA_MEMORY_WASM32;
    info->artifact_kinds=pxa_wamr_engine_build_artifact_kinds();
    info->manifest_major=PXA_PACKAGE_MANIFEST_FORMAT_MAJOR;
    info->manifest_minor=PXA_PACKAGE_MANIFEST_FORMAT_MINOR;
    for (size_t i=0;i<info->activation.service_count;++i)
        /* App-scoped FS features depend on its permission/volume roots. Do not
         * expose the foreground app's roots as a promise to another package. */
        if(info->services[i].service == PXA_FS_SERVICE_ID)
            info->unknown_features |= UINT32_C(1) << i;
    return true;
}

static void launch_notice(const char *zh, const char *en) {
    pxa_esp_ui_shell_post_toast(pxa_esp_host_locale_is_chinese() ? zh : en, 5000);
}

static void post_launch_failure(const char *stage, pxa_status_t status,
                                const pxa_wamr_memory_failure_t *memory) {
    char message[160];
    const bool zh = pxa_esp_host_locale_is_chinese();
    if (memory != NULL && memory->requested_bytes != 0 &&
        status == PXA_STATUS_RESOURCE_LIMIT) {
        size_t needed = memory->requested_bytes;
        size_t largest = memory->largest_block_bytes;
        const char *reason = largest < needed
            ? (zh ? "连续内存不足" : "Not enough contiguous memory")
            : (zh ? "连续内存分配失败" : "Contiguous allocation failed");
        snprintf(message, sizeof(message),
                 zh ? "%s\n需要 %zu KiB，最大连续块 %zu KiB"
                    : "%s\nNeed %zu KiB, largest block %zu KiB",
                 reason, needed / 1024 + (needed % 1024 != 0), largest / 1024);
    } else {
        const char *reason;
        switch (status) {
        case PXA_STATUS_RESOURCE_LIMIT:
            reason = zh ? "启动资源不足" : "Insufficient startup resources";
            break;
        case PXA_STATUS_UNSUPPORTED:
            reason = zh ? "设备不支持此应用" : "App unsupported on this device";
            break;
        case PXA_STATUS_DENIED:
            reason = zh ? "应用访问被拒绝" : "App access denied";
            break;
        case PXA_STATUS_NOT_FOUND:
            reason = zh ? "找不到应用所需文件或组件" : "Required file or component missing";
            break;
        case PXA_STATUS_IO_ERROR:
            reason = zh ? "应用存储读写失败" : "App storage read/write failed";
            break;
        case PXA_STATUS_BUSY:
            reason = zh ? "启动资源正忙" : "Startup resources are busy";
            break;
        default:
            reason = zh ? "应用启动失败" : "App launch failed";
            break;
        }
        snprintf(message, sizeof(message), "%s\n%s (%ld)", reason, stage, (long)status);
    }
    pxa_esp_ui_shell_post_toast(message, 5000);
}

static int start_verified(const char *identity) {
    uint64_t launch_phase[7] = {host_now_us(NULL)};
    if(g_store_install && g_store_install->self_update &&
        !strcmp(identity,g_store_install->preview.id)) {
        pxa_esp_ui_shell_post_toast(pxa_esp_host_locale_is_chinese()?
            "应用正在更新，请稍后再打开":"App is updating. Please try again shortly.",2600);
        return 0;
    }
    pxa_package_manifest_t *manifest = NULL;
    pxa_activation_plan_t *plan = NULL;
    pxa_package_host_profile_t host_profile;
    pxa_package_activation_profile_t capabilities;
    pxa_esp_services_config_t services_config;
    pxa_esp_services_result_t services_result;
    pxa_package_service_capability_t service_capabilities
        [PXA_ESP_HOST_MAX_SERVICES];
    char root[PXA_ESP_HOST_MAX_PATH];
    uint8_t *encoded = NULL;
    void *manifest_workspace = NULL;
    size_t manifest_workspace_size;
    size_t encoded_size;
    size_t plan_size;
    size_t index;
    uint64_t main_instance;
    pxa_status_t status = PXA_STATUS_INTERNAL;
    const char *failed_stage;
    pxa_wamr_memory_failure_t memory_failure = {0};
    int toast_posted = 0;
    pxa_esp_app_storage_t *app_storage=NULL;
    uint64_t media_mount_epoch=0;
    char private_root[PXA_ESP_PACKAGE_ROOT_BYTES],media_relative[256];
    if(g_host.retired_storage) {
        (void)pxa_esp_app_storage_close(&g_host.retired_storage);
        if (g_host.retired_storage) {
            launch_notice("上一个应用的存储仍在使用中", "Previous app storage is still in use");
            return 0;
        }
    }
    if (!pxa_esp_package_store_is_enabled(identity)) {
        ESP_LOGW(PXA_ESP_HOST_TAG, "Launch denied for disabled Package %s",
                 identity);
        launch_notice("应用已停用或当前不可用", "App is disabled or unavailable");
        return 0;
    }
    pxa_posix_installer_result_t verification = {
        .struct_size = sizeof(verification), .manifest = &manifest,
        .root = root, .root_capacity = sizeof(root)};
    if (!pxa_esp_package_store_prepare_launch(identity, &verification)) {
        launch_notice("应用信息读取失败", "Unable to read app information");
        return 0;
    }
    encoded = verification.encoded;
    encoded_size = verification.encoded_capacity;
    manifest_workspace = verification.manifest_workspace;
    manifest_workspace_size = verification.manifest_workspace_size;
    launch_phase[1] = host_now_us(NULL);
    stop_active(PXA_STOP_REPLACED);
    launch_phase[2] = host_now_us(NULL);
    if (g_host.retired_storage) {
        free(manifest_workspace);
        free(encoded);
        launch_notice("上一个应用的存储仍在使用中", "Previous app storage is still in use");
        return 0;
    }
    const char *storage_stage="open";
    status=pxa_esp_package_store_open_storage(identity,&app_storage,&media_mount_epoch,
        media_relative,sizeof(media_relative),&verification);
    if(status==PXA_STATUS_OK && !app_storage) {
        storage_stage="legacy-migrate";
        status=pxa_esp_package_store_migrate_storage(identity,root,sizeof(root));
    }
    if(status!=PXA_STATUS_OK) {
        ESP_LOGE(PXA_ESP_HOST_TAG,"Storage activation failed for %s: %ld (stage=%s)",identity,(long)status,storage_stage);
        (void)pxa_esp_app_storage_close(&app_storage);
        if(app_storage)g_host.retired_storage=app_storage;
        free(manifest_workspace);
        free(encoded);
        post_launch_failure(storage_stage, status, NULL);
        return 0;
    }
    launch_phase[3] = host_now_us(NULL);
    host_log_heap_usage("launch-begin");
    if (!activation_memory_begin(manifest_workspace, manifest_workspace_size,
                                 encoded, encoded_size)) {
        ESP_LOGE(PXA_ESP_HOST_TAG,
                 "Activation memory ownership transfer failed for %s",
                 identity);
        free(manifest_workspace);
        free(encoded);
        (void)pxa_esp_app_storage_close(&app_storage);
        if(app_storage)g_host.retired_storage=app_storage;
        launch_notice("应用启动内存初始化失败", "Unable to initialize app memory");
        return 0;
    }
    /* Manifest views reference encoded + manifest_workspace; keep both
     * alive until activation completes. */
    g_host.activation.manifest_workspace_keep = manifest_workspace;
    g_host.activation.encoded_keep = encoded;
    g_host.activation.active_manifest = manifest;
    g_host.activation.app_storage=app_storage;
    g_host.activation.active_components = activation_alloc(
        (size_t)manifest->component_count *
        sizeof(g_host.activation.active_components[0]));
    if (g_host.activation.active_components == NULL) {
        ESP_LOGE(PXA_ESP_HOST_TAG,
                 "Active component table allocation failed for %s", identity);
        stop_active(PXA_STOP_FAULT);
        launch_notice("内存不足，无法加载应用组件", "Not enough memory to load app components");
        return 0;
    }
    g_host.activation.active_component_capacity = manifest->component_count;
    snprintf(g_host.activation.active_package_root, sizeof(g_host.activation.active_package_root),
             "%s", root);
    status = pxa_esp_resource_memory_begin();
    if (status != PXA_STATUS_OK) {
        ESP_LOGE(PXA_ESP_HOST_TAG, "Resource budget initialization failed for %s", identity);
        stop_active(PXA_STOP_FAULT);
        post_launch_failure("resource-budget", status, NULL);
        return 0;
    }
    if (!pxa_esp_ui_assets_begin(manifest,
                                 g_host.activation.active_package_root)) {
        ESP_LOGE(PXA_ESP_HOST_TAG,
                 "UI asset cache initialization failed for %s", identity);
        stop_active(PXA_STOP_FAULT);
        launch_notice("应用界面资源初始化失败", "Unable to initialize app UI assets");
        return 0;
    }
    if (!pxa_esp_audio_bind_package(
            manifest, g_host.activation.active_package_root)) {
        ESP_LOGE(PXA_ESP_HOST_TAG,
                 "Audio asset binding failed for %s", identity);
        stop_active(PXA_STOP_FAULT);
        launch_notice("应用音频资源初始化失败", "Unable to initialize app audio assets");
        return 0;
    }

#define PXA_ESP_START_FAIL(stage_name, failure_status)                         \
    do {                                                                         \
        failed_stage = (stage_name);                                            \
        status = (failure_status);                                              \
        goto failed;                                                            \
    } while (0)

    status = reset_runtime(manifest->component_count + 1u);
    if (status != PXA_STATUS_OK) {
        PXA_ESP_START_FAIL("reset-runtime", status);
    }
    status = initialize_engine(manifest->component_count + 1u);
    if (status != PXA_STATUS_OK) {
        PXA_ESP_START_FAIL("initialize-engine", status);
    }
    memset(&services_config, 0, sizeof(services_config));
    services_config.runtime = g_host.activation.runtime;
    services_config.manifest = manifest;
    services_config.identity = identity;
    services_config.package_root = g_host.activation.active_package_root;
    if(app_storage)services_config.app_storage=app_storage;
    else {
        status=pxa_esp_package_store_storage_paths(identity,private_root,sizeof(private_root),media_relative,sizeof(media_relative));
        if(status!=PXA_STATUS_OK)PXA_ESP_START_FAIL("resolve-app-storage",status);
        services_config.private_root=private_root;
    }
    services_config.media_mount_epoch=media_mount_epoch;
    services_config.media_relative=media_relative;
    services_config.assets_notify = on_assets_completion_ready;
    services_config.allocator_context =
        &g_host.activation.activation_memory;
    services_config.allocate = activation_workspace_alloc;
#if PXA_ENABLE_PERMISSIONS
    services_config.permission_prompt = request_runtime_permission_prompt;
#endif
    services_config.net_notify = on_net_completion_ready;
    services_config.work_context = NULL;
    services_config.complete_work = complete_work;
    services_config.cancel_work = cancel_work;
    services_config.work_epoch = g_host.work_epoch;
    services_config.color_scheme = g_host.color_scheme;
    {
        /* The UI service otherwise starts from a legacy 320x240 default, so
         * Guests would lay out for the wrong panel. Seed it with the real
         * display metrics and safe insets before any component binds. */
        lv_display_t *display;
        lv_lock();
        display = lv_display_get_default();
        if (display != NULL) {
            services_config.primary_width =
                (uint32_t)lv_display_get_horizontal_resolution(display);
            services_config.primary_height =
                (uint32_t)lv_display_get_vertical_resolution(display);
            uint32_t dpi = lv_display_get_dpi(display);
            services_config.density_q16 = dpi != 0
                ? (uint32_t)(((uint64_t)dpi * UINT32_C(65536) + 80u) / 160u)
                : UINT32_C(65536);
        }
        lv_unlock();
        portENTER_CRITICAL(&g_process_state_lock);
        if (g_host.window_insets_valid) {
            services_config.safe_insets[0] = g_host.safe_insets.top;
            services_config.safe_insets[1] = g_host.safe_insets.right;
            services_config.safe_insets[2] = g_host.safe_insets.bottom;
            services_config.safe_insets[3] = g_host.safe_insets.left;
            split_display_insets(&g_host.system_bar_insets,
                services_config.system_bar_insets, services_config.system_gesture_insets);
        }
        services_config.display_shape = g_host.display_shape;
        memcpy(services_config.corner_radii, g_host.corner_radii,
               sizeof(services_config.corner_radii));
        portEXIT_CRITICAL(&g_process_state_lock);
    }
    status = pxa_esp_services_initialize(
        &g_host.activation.services, &services_config, &services_result);
    if (status != PXA_STATUS_OK) {
        if (services_result.issue ==
            PXA_ESP_SERVICES_ISSUE_INVALID_PERMISSIONS) {
            pxa_esp_ui_shell_post_toast("应用权限声明无效", 1800);
            toast_posted = 1;
        } else if (services_result.issue ==
                   PXA_ESP_SERVICES_ISSUE_REQUIRED_PERMISSION_DENIED) {
            ESP_LOGW(PXA_ESP_HOST_TAG,
                     "Launch denied by required permission policy for %s",
                     identity);
            pxa_esp_ui_shell_post_toast("应用所需权限未授权", 1800);
            toast_posted = 1;
        } else if (services_result.issue ==
                   PXA_ESP_SERVICES_ISSUE_INVALID_JOB) {
            pxa_esp_ui_shell_post_toast("应用任务声明无效", 1800);
            toast_posted = 1;
        }
        PXA_ESP_START_FAIL(
            services_result.stage == NULL ? "initialize-services"
                                          : services_result.stage,
            status);
    }
    pxa_esp_package_store_publish_loaded_policy(identity, g_host.activation.app_storage,
        manifest, g_host.activation.services.permission);
    if (g_host.activation.services.ui != NULL) {
        pxa_ui_theme_snapshot_t theme = {0};
        static const uint16_t sizes[PXA_UI_THEME_FONT_COUNT] = {
            12u, 14u, 16u, 20u, 24u, 28u
        };
        theme.generation = g_host.ui_theme_generation;
        theme.color_scheme = g_host.color_scheme;
        memcpy(theme.rgba, g_host.ui_theme.rgba, sizeof(theme.rgba));
        memcpy(theme.typography_px, sizes, sizeof(sizes));
        (void)pxa_ui_update_theme(g_host.activation.services.ui, &theme);
    }
    if (!allocate_job_slots(
            g_host.activation.services.job_component_count)) {
        PXA_ESP_START_FAIL("allocate-job-slots", PXA_STATUS_RESOURCE_LIMIT);
    }
    /* Activation plan + coordinator. */
    memset(&host_profile, 0, sizeof(host_profile));
    host_profile.target =
        (pxa_bytes_t){(const uint8_t *)PXA_ESP_HOST_TARGET,
                      sizeof(PXA_ESP_HOST_TARGET) - 1u};
    host_profile.engine = (pxa_bytes_t){(const uint8_t *)"wamr", 4};
    host_profile.engine_abi =
        (pxa_bytes_t){(const uint8_t *)PXSYS_WAMR_ENGINE_ABI,
                      sizeof(PXSYS_WAMR_ENGINE_ABI) - 1u};
    host_profile.memory_model = PXA_MEMORY_WASM32;
    pxa_esp_ime_attach(g_host.activation.runtime,g_host.engine,&g_host.engine_ops,
        &host_profile,allocate_instance_id,post_command,wake_runtime_thread);
    host_service_capabilities(&capabilities, service_capabilities,
        pxa_esp_fs_roots_features(g_host.activation.services.fs_roots) |
        (g_host.activation.services.fs ? PXA_FS_FEATURE_ASYNC_ATOMIC_WRITE : 0),
        pxa_wamr_engine_execution_models(g_host.engine));
    plan_size =
        pxa_activation_plan_workspace_size(manifest->component_count);
    g_host.activation.plan_workspace = activation_alloc(plan_size);
    if (g_host.activation.plan_workspace == NULL) {
        PXA_ESP_START_FAIL("allocate-activation-plan", PXA_STATUS_RESOURCE_LIMIT);
    }
    status = pxa_activation_plan_prepare(
        g_host.activation.plan_workspace, plan_size, manifest, &capabilities,
        &host_profile,
        (pxa_bytes_t){
            (const uint8_t *)g_host.activation.active_package_root,
            strlen(g_host.activation.active_package_root)},
        &plan);
    if (status != PXA_STATUS_OK) {
        char reason[128];
        log_activation_compatibility(manifest, &capabilities, &host_profile,
                                     reason, sizeof(reason));
        pxa_esp_ui_shell_post_toast(
            reason[0] != '\0' ? reason : "应用与设备不兼容", 5000);
        toast_posted = 1;
        PXA_ESP_START_FAIL("prepare-activation-plan", status);
    }
    {
        size_t coordinator_size =
            pxa_activation_coordinator_workspace_size(plan);
        g_host.activation.coordinator_workspace = activation_alloc(coordinator_size);
        if (g_host.activation.coordinator_workspace == NULL) {
            PXA_ESP_START_FAIL("allocate-activation-coordinator",
                               PXA_STATUS_RESOURCE_LIMIT);
        }
        status = pxa_activation_coordinator_init(
            g_host.activation.coordinator_workspace, coordinator_size, g_host.activation.runtime,
            plan, &g_host.engine_ops, &g_host.activation.coordinator);
        if (status != PXA_STATUS_OK) {
            PXA_ESP_START_FAIL("initialize-activation-coordinator", status);
        }
    }
    snprintf(g_host.activation.active_identity, sizeof(g_host.activation.active_identity), "%s",
             identity);
    copy_permission_prompt_name(g_host.activation.active_name, sizeof(g_host.activation.active_name),
                                manifest->name, identity);
    status = pxa_ipc_broker_set_allocator(
        g_host.activation.services.ipc, NULL, ipc_alloc, ipc_release);
    if (status != PXA_STATUS_OK) {
        PXA_ESP_START_FAIL("configure-ipc-allocator", status);
    }
    status = pxa_ipc_broker_set_endpoint_resolver(
        g_host.activation.services.ipc, NULL, resolve_ipc_endpoint);
    if (status != PXA_STATUS_OK) {
        PXA_ESP_START_FAIL("configure-ipc-endpoint-resolver", status);
    }
    /* Reserve endpoint names now; providers are activated by their first
     * caller so unused services consume no WAMR instance memory. */
    for (index = 0; index < manifest->ipc_endpoint_count; ++index) {
        pxa_package_ipc_endpoint_t *endpoint = &manifest->ipc_endpoints[index];
        status = pxa_ipc_endpoint_declare(g_host.activation.services.ipc,
                                          endpoint->name);
        if (status != PXA_STATUS_OK) {
            pxa_esp_ui_shell_post_toast("应用 IPC 初始化失败", 1800);
            toast_posted = 1;
            PXA_ESP_START_FAIL("declare-ipc-endpoint", status);
        }
    }
    pxa_esp_audio_set_suspended(true);
    main_instance = allocate_instance_id();
    (void)pxa_wamr_engine_take_memory_failure(g_host.engine);
    launch_phase[4] = host_now_us(NULL);
    status = activate_component_profiled(
        (pxa_bytes_t){(const uint8_t *)"main", 4}, main_instance,
        &g_host.activation.active_component);
    launch_phase[5] = host_now_us(NULL);
    if (status != PXA_STATUS_OK) {
        memory_failure = pxa_wamr_engine_take_memory_failure(g_host.engine);
        PXA_ESP_START_FAIL("activate-main-component", status);
    }
    if (!track_active_component(g_host.activation.active_component)) {
        PXA_ESP_START_FAIL("track-main-component", PXA_STATUS_RESOURCE_LIMIT);
    }
    g_host.activation.active_instance_id = main_instance;
    g_host.activation.package_instance_id = main_instance;
    /* Guest start can subscribe before the system foregrounds the Window. */
    portENTER_CRITICAL(&g_clock_slots_lock);
    pxa_host_clock_slots_pause_component(&g_host.clock_slots,
                                          g_host.activation.active_component,
                                          1, host_now_us(NULL));
    portEXIT_CRITICAL(&g_clock_slots_lock);
    rearm_clock_timer();
    g_host.lifecycle_effective = 0;
    /* Startup is suspended until System foregrounds this instance. There is
     * no background transition to report before its first foreground. */
    g_host.lifecycle_delivered = PXA_HOST_SYSTEM_LIFECYCLE_BACKGROUND;
    update_window_snapshot(g_host.activation.active_component, NULL);
    (void)pxa_ipc_flush(g_host.activation.services.ipc);
    /* A main-loop handler may not return until stop. Publish activation before
     * its first event so System can foreground the Window and dismiss launch. */
    int main_loop = manifest->component_count == 1 &&
        (manifest->components[0].flags & PXA_PACKAGE_COMPONENT_FLAG_MAIN_LOOP);
    if (!main_loop && !drain_active_events()) {
        PXA_ESP_START_FAIL("drain-startup-events", PXA_STATUS_INTERNAL);
    }
    publish_active_state();
    refresh_input_capture_state();
    host_log_heap_usage("launch-ready");
    host_log_wamr_usage();
    ESP_LOGI(PXA_ESP_HOST_TAG, "Started verified Package %s", identity);
    launch_phase[6] = host_now_us(NULL);
    ESP_LOGI(PXA_ESP_HOST_TAG,
        "Launch timing: id=%s manifest_us=%llu previous_stop_us=%llu storage_us=%llu setup_us=%llu main_us=%llu startup_events_us=%llu total_us=%llu",
        identity,
        (unsigned long long)(launch_phase[1]-launch_phase[0]),
        (unsigned long long)(launch_phase[2]-launch_phase[1]),
        (unsigned long long)(launch_phase[3]-launch_phase[2]),
        (unsigned long long)(launch_phase[4]-launch_phase[3]),
        (unsigned long long)(launch_phase[5]-launch_phase[4]),
        (unsigned long long)(launch_phase[6]-launch_phase[5]),
        (unsigned long long)(launch_phase[6]-launch_phase[0]));
    return 1;

failed:
    ESP_LOGE(PXA_ESP_HOST_TAG, "Package launch failed at %s: id=%s status=%d",
             failed_stage, identity, (int)status);
    host_log_heap_usage("launch-failed");
    stop_active(PXA_STOP_FAULT);
    host_log_heap_usage("launch-cleanup");
    if (!toast_posted) {
        post_launch_failure(failed_stage, status, &memory_failure);
    }
    return 0;
}

#undef PXA_ESP_START_FAIL

/* --- independent system maintenance and deadline-driven Clock ---------- */

static void on_maintenance_timer(void *arg) {
    uint64_t now_us;
    (void)arg;
    now_us = host_now_us(NULL);
    if (now_us >= g_host.next_maintenance_us) {
        g_host.next_maintenance_us =
            now_us + PXA_ESP_HOST_MAINTENANCE_PERIOD_US;
        (void)post_maintenance(PXA_ESP_HOST_CMD_SENSOR_MAINTENANCE);
        (void)post_maintenance(PXA_ESP_HOST_CMD_NET_MAINTENANCE);
        (void)post_maintenance(PXA_ESP_HOST_CMD_WINDOW_MAINTENANCE);
    }
    (void)post_maintenance(PXA_ESP_HOST_CMD_LEASE_MAINTENANCE);
    mark_scheduler_maintenance_due();
}

static void on_clock_timer(void *arg) {
    pxa_host_clock_tick_t ticks[PXA_HOST_CLOCK_SLOT_COUNT];
    pxa_esp_host_command_t command;
    size_t count, index;
    uint64_t now_us = host_now_us(NULL);
    (void)arg;
    portENTER_CRITICAL(&g_clock_slots_lock);
    count = pxa_host_clock_slots_take_due(
        &g_host.clock_slots, now_us, ticks, PXA_HOST_CLOCK_SLOT_COUNT);
    const int sensor_due = pxa_host_clock_take_sensor(&g_host.clock_slots, now_us);
    portEXIT_CRITICAL(&g_clock_slots_lock);
    if (sensor_due) (void)post_maintenance(PXA_ESP_HOST_CMD_SENSOR_MAINTENANCE);
    for (index = 0; index < count; ++index) {
        memset(&command, 0, sizeof(command));
        command.type = (uint8_t)PXA_ESP_HOST_CMD_TICK;
        command.payload.tick.slot = ticks[index].slot;
        command.payload.tick.generation = ticks[index].generation;
        if (!post_command(&command)) {
            portENTER_CRITICAL(&g_clock_slots_lock);
            pxa_host_clock_slots_post_failed(
                &g_host.clock_slots, ticks[index].slot,
                ticks[index].generation);
            portEXIT_CRITICAL(&g_clock_slots_lock);
        }
    }
    rearm_clock_timer();
}

/* --- watchdog: ask before terminating overdue guest calls ---------------- */

static void check_guest_watchdog(pxa_wamr_engine_t *engine) {
    pxa_esp_ui_unresponsive_prompt_t prompt;
    pxa_esp_host_public_state_t public_state;
    uint32_t prompt_id;
    int prompt_pending;
    if (pxa_esp_ime_poll_deadline(host_now_us(NULL))) {
        ESP_LOGW(PXA_ESP_HOST_TAG,"Input method callback timed out; isolating provider");
        return;
    }
    /* A package can only have one actionable operator decision. Further
     * deadline expirations are folded into the existing prompt. */
    portENTER_CRITICAL(&g_wamr_watchdog_lock);
    prompt_pending = g_host.unresponsive_prompt_id != 0;
    portEXIT_CRITICAL(&g_wamr_watchdog_lock);
    if (prompt_pending) {
        if (!pxa_wamr_engine_expired_call_pending(engine)) {
            dismiss_unresponsive_prompt();
            ESP_LOGI(PXA_ESP_HOST_TAG, "Guest recovered; dismissing unresponsive prompt");
        }
        return;
    }
    if (!pxa_wamr_engine_take_expired_deadline(engine,
                                               host_now_us(NULL))) {
        return;
    }
    portENTER_CRITICAL(&g_wamr_watchdog_lock);
    if (g_host.unresponsive_prompt_id != 0) {
        portEXIT_CRITICAL(&g_wamr_watchdog_lock);
        return;
    }
    prompt_id = ++g_host.next_unresponsive_prompt_id;
    if (prompt_id == 0) prompt_id = ++g_host.next_unresponsive_prompt_id;
    g_host.unresponsive_prompt_id = prompt_id;
    portEXIT_CRITICAL(&g_wamr_watchdog_lock);
    public_state_snapshot(&public_state);
    if (!public_state.package_active) {
        portENTER_CRITICAL(&g_wamr_watchdog_lock);
        if (g_host.unresponsive_prompt_id == prompt_id)
            g_host.unresponsive_prompt_id = 0;
        portEXIT_CRITICAL(&g_wamr_watchdog_lock);
        return;
    }
    memset(&prompt, 0, sizeof(prompt));
    prompt.prompt_id = prompt_id;
    copy_utf8_c_string(prompt.app_name, sizeof(prompt.app_name),
                       public_state.name[0] == '\0' ? public_state.identity
                                                    : public_state.name);
    pxa_esp_surface_runtime_modal_enter();
    if (!pxa_esp_ui_shell_post_unresponsive_prompt(&prompt)) {
        portENTER_CRITICAL(&g_wamr_watchdog_lock);
        if (g_host.unresponsive_prompt_id == prompt_id)
            g_host.unresponsive_prompt_id = 0;
        portEXIT_CRITICAL(&g_wamr_watchdog_lock);
        pxa_esp_surface_runtime_modal_leave();
        (void)pxa_wamr_engine_terminate_active_call(engine);
        ESP_LOGE(PXA_ESP_HOST_TAG,
                 "Guest callback exceeded %u ms; prompt unavailable, terminating it",
                 (unsigned)CONFIG_PXA_CALL_TIMEOUT_MS);
        return;
    }
    ESP_LOGW(PXA_ESP_HOST_TAG,
             "Guest callback exceeded %u ms; awaiting user decision",
             (unsigned)CONFIG_PXA_CALL_TIMEOUT_MS);
}

static void on_watchdog_timer(void *arg) {
    (void)arg;
    portENTER_CRITICAL(&g_wamr_watchdog_lock);
    pxa_wamr_engine_t *engine = g_host.watchdog_enabled ? g_host.engine : NULL;
    if (engine != NULL) g_host.watchdog_in_flight = 1;
    portEXIT_CRITICAL(&g_wamr_watchdog_lock);
    if (engine == NULL) return;
    check_guest_watchdog(engine);
    portENTER_CRITICAL(&g_wamr_watchdog_lock);
    g_host.watchdog_in_flight = 0;
    portEXIT_CRITICAL(&g_wamr_watchdog_lock);
}

/* --- command loop -------------------------------------------------------- */

/* A full Core mailbox is backpressure, not successful delivery. Keep the
 * source edge until accepted; all UI work remains on the runtime owner task. */
static int prepare_pointer(const pxa_host_pointer_event_t *event) {
    if (g_host.activation.services.ui == NULL ||
        g_host.activation.ui_component == PXA_COMPONENT_INVALID ||
        event->instance_id == 0 ||
        event->instance_id != g_host.activation.active_instance_id)
        return 1;
    uint8_t value[12] = {0};
    value[0] = event->id;
    value[1] = event->phase;
    pxa_write_u32(value + 4, (uint32_t)event->x);
    pxa_write_u32(value + 8, (uint32_t)event->y);
    const pxa_status_t status = pxa_ui_queue_event(
        g_host.activation.services.ui, g_host.activation.ui_component,
        event->surface, event->node, PXA_UI_EVENT_POINTER,
        event->phase == PXA_HOST_POINTER_MOVE_PHASE
            ? 0 : PXA_UI_EVENT_FLAG_RELIABLE,
        event->timestamp_us, value, sizeof(value));
    if (status == PXA_STATUS_BUSY || status == PXA_STATUS_RESOURCE_LIMIT) return 0;
    if (status == PXA_STATUS_OK) {
        pxa_esp_surface_note_pointer_delivered(event->timestamp_us, host_now_us(NULL));
        if (event->phase != PXA_HOST_POINTER_MOVE_PHASE) {
#if PXA_AUDIO_LATENCY_TRACE
            esp_log_write(ESP_LOG_INFO, "AudioTrace", "AudioTrace: input us=%llu sampled=%llu phase=%u x=%d y=%d\n",
                (unsigned long long)host_now_us(NULL),
                (unsigned long long)event->timestamp_us,
                (unsigned)event->phase, (int)event->x, (int)event->y);
#endif
            ESP_LOGD(PXA_ESP_HOST_TAG, "pointer accepted id=%u phase=%u x=%d y=%d",
                (unsigned)event->id, (unsigned)event->phase, (int)event->x, (int)event->y);
        }
    }
    return 1; /* Stale/unsubscribed targets do not hold up other input. */
}

static int dispatch_pending_pointer(void) {
    pxa_host_pointer_event_t event;
    uint32_t epoch;
    int available;
    uint64_t now = host_now_us(NULL);
    portENTER_CRITICAL(&g_pointer_mailbox_lock);
    available = pxa_host_pointer_mailbox_peek(&g_host.pointer_mailbox, now,
        PXA_ESP_HOST_POINTER_MOVE_MIN_INTERVAL_US, &event, &epoch);
    portEXIT_CRITICAL(&g_pointer_mailbox_lock);
    if (!available) return 0;
    const int accepted = prepare_pointer(&event);
    if (accepted) {
        portENTER_CRITICAL(&g_pointer_mailbox_lock);
        (void)pxa_host_pointer_mailbox_commit(&g_host.pointer_mailbox,
            &event, epoch, now);
        portEXIT_CRITICAL(&g_pointer_mailbox_lock);
    }
    /* Only dispatch Guest code after committing the snapshot: a callback may
     * suspend, replace the UI or enter the retained native main loop. */
    drain_active_events();
    /* A callback may have freed Core slots. Retry pending input on the next
     * owner iteration instead of sleeping until an unrelated notification. */
    return 1;
}

static void post_ui_event(const pxa_esp_host_command_t *command) {
    const pxa_host_ui_event_t *event = &command->payload.ui_event;
    const int has_value = event->kind == PXA_UI_EVENT_VALUE_CHANGED ||
                          event->kind == PXA_UI_EVENT_SCROLL ||
                          event->kind == PXA_UI_EVENT_KEY;
    const int has_text = event->kind == PXA_UI_EVENT_TEXT &&
                         event->text_size != 0;
    if (g_host.activation.services.ui == NULL || g_host.activation.ui_component == PXA_COMPONENT_INVALID)
        return;
    if (event->instance_id == 0 ||
        event->instance_id != g_host.activation.active_instance_id) {
        return;
    }
    (void)pxa_ui_queue_event(
        g_host.activation.services.ui, g_host.activation.ui_component,
        event->surface, event->node, event->kind, event->flags,
        event->timestamp_us,
        has_text ? pxa_host_ui_event_text(event)
                 : has_value ? &event->value : NULL,
        has_text ? event->text_size
                 : has_value ? sizeof(event->value) : 0);
    drain_active_events();
}

/* Called while the command is still at the queue head. Backpressure leaves it
 * there until the Guest consumes events; no retry allocation or extra queue. */
static int prepare_controller(const pxa_esp_host_command_t *command) {
    const pxa_host_controller_event_t *event =
        &command->payload.controller;
    uint8_t value[8] = {0};
    if (g_host.activation.services.ui == NULL ||
        g_host.activation.ui_component == PXA_COMPONENT_INVALID ||
        event->instance_id == 0 ||
        event->instance_id != g_host.activation.active_instance_id)
        return 1;
    pxa_ui_service_t *ui = g_host.activation.services.ui;
    const pxa_component_t component = g_host.activation.ui_component;
    const uint32_t axes_generation = pxa_ui_event_target_generation(
        ui, component, PXA_UI_PRIMARY_SURFACE, 1u, PXA_UI_EVENT_CONTROLLER_AXES);
    const uint32_t generation = pxa_ui_event_target_generation(
        ui, component, PXA_UI_PRIMARY_SURFACE, 1u, PXA_UI_EVENT_CONTROLLER_STATE);
    const uint32_t buttons = event->buttons | (axes_generation ? 0 : event->stick_buttons);
    if (!generation) g_host.controller_state.valid = 0;
    else if (!pxa_host_controller_state_matches(&g_host.controller_state,
                 event->instance_id, generation, event->controller, event->connected, buttons)) {
        value[0] = event->controller;
        value[1] = event->connected;
        pxa_write_u32(value + 4, buttons);
        const pxa_status_t status = pxa_ui_queue_event(ui, component,
            PXA_UI_PRIMARY_SURFACE, 1u, PXA_UI_EVENT_CONTROLLER_STATE,
            PXA_UI_EVENT_FLAG_RELIABLE, event->timestamp_us, value, sizeof(value));
        if (status == PXA_STATUS_OK)
            pxa_host_controller_state_accept(&g_host.controller_state,
                event->instance_id, generation, event->controller, event->connected, buttons);
        if (status == PXA_STATUS_BUSY || status == PXA_STATUS_RESOURCE_LIMIT) return 0;
    }
    if (axes_generation) {
        uint8_t axes[12] = {event->controller, event->sticks};
        for (unsigned j = 0; j < 4; ++j)
            if (event->sticks & (1u << (j / 2)))
                pxa_write_u16(axes + 4 + j * 2, (uint16_t)event->axes[j]);
        if (g_host.controller_axes_generation != axes_generation ||
            g_host.controller_axes_instance != event->instance_id ||
            memcmp(g_host.controller_axes, axes, sizeof(axes))) {
            const pxa_status_t status = pxa_ui_queue_event(ui, component,
                PXA_UI_PRIMARY_SURFACE, 1u, PXA_UI_EVENT_CONTROLLER_AXES,
                PXA_UI_EVENT_FLAG_COALESCIBLE, event->timestamp_us, axes, sizeof(axes));
            if (status == PXA_STATUS_OK) {
                g_host.controller_axes_generation = axes_generation;
                g_host.controller_axes_instance = event->instance_id;
                memcpy(g_host.controller_axes, axes, sizeof(axes));
            }
            if (status == PXA_STATUS_BUSY || status == PXA_STATUS_RESOURCE_LIMIT) return 0;
        }
    } else g_host.controller_axes_generation = 0;
    return 1;
}

static void apply_color_scheme(pxa_ui_color_scheme_t color_scheme) {
    pxa_ui_environment_t environment;
    if (g_host.color_scheme == color_scheme) return;
    g_host.color_scheme = color_scheme;
    if (g_host.activation.services.ui != NULL) {
        pxa_ui_theme_snapshot_t theme;
        if (pxa_ui_get_theme(g_host.activation.services.ui, &theme) == PXA_STATUS_OK) {
            theme.color_scheme = color_scheme;
            theme.generation = ++g_host.ui_theme_generation;
            if (theme.generation == 0) theme.generation = ++g_host.ui_theme_generation;
            (void)pxa_ui_update_theme(g_host.activation.services.ui, &theme);
            drain_active_events();
        }
    }
    if (g_host.activation.services.ui == NULL ||
        g_host.activation.ui_component == PXA_COMPONENT_INVALID)
        return;
    if (pxa_ui_get_environment(g_host.activation.services.ui,
                               g_host.activation.ui_component,
                               PXA_UI_PRIMARY_SURFACE, &environment) !=
        PXA_STATUS_OK)
        return;
    if (environment.color_scheme == color_scheme)
        return;
    environment.color_scheme = color_scheme;
    if (pxa_ui_update_environment(g_host.activation.services.ui,
                                  g_host.activation.ui_component,
                                  &environment) == PXA_STATUS_OK)
        drain_active_events();
}

static void apply_ui_palette(const uint32_t rgba[PXA_UI_THEME_ROLE_COUNT]) {
    if (memcmp(g_host.ui_theme.rgba, rgba,
               sizeof(g_host.pending_ui_palette)) == 0) return;
    memcpy(g_host.ui_theme.rgba, rgba, sizeof(g_host.pending_ui_palette));
    if (g_host.ui_adapter != NULL)
        (void)pxa_lvgl_ui_set_theme(g_host.ui_adapter, &g_host.ui_theme);
    if (g_host.activation.services.ui != NULL) {
        pxa_ui_theme_snapshot_t theme;
        if (pxa_ui_get_theme(g_host.activation.services.ui, &theme) == PXA_STATUS_OK) {
            theme.color_scheme = g_host.color_scheme;
            theme.generation = ++g_host.ui_theme_generation;
            if (theme.generation == 0) theme.generation = ++g_host.ui_theme_generation;
            memcpy(theme.rgba, rgba, sizeof(theme.rgba));
            (void)pxa_ui_update_theme(g_host.activation.services.ui, &theme);
            drain_active_events();
        }
    } else {
        ++g_host.ui_theme_generation;
        if (g_host.ui_theme_generation == 0) ++g_host.ui_theme_generation;
    }
}

/* The board publishes its DPI through the LVGL display. Read it both before
 * onStart and on profile changes: the adapter is constructed before the
 * integration publishes the board profile, so its initial values can be stale.
 * Surface sizes/insets stay in pixels; UI lengths and Canvas pointers use dp. */
static void read_display_environment(pxa_ui_environment_t *environment, pxa_component_t component) {
    lv_display_t *display;
    lv_lock();
    display = lv_display_get_default();
    if (display != NULL) {
        uint32_t dpi = lv_display_get_dpi(display);
        environment->width = (uint32_t)lv_display_get_horizontal_resolution(display);
        environment->height = (uint32_t)lv_display_get_vertical_resolution(display);
        environment->density_q16 = dpi != 0
            ? (uint32_t)(((uint64_t)dpi * UINT32_C(65536) + 80u) / 160u)
            : UINT32_C(65536);
    }
    lv_unlock();
    portENTER_CRITICAL(&g_process_state_lock);
    if (g_host.window_insets_valid) {
        environment->safe_insets[0] = g_host.safe_insets.top;
        environment->safe_insets[1] = g_host.safe_insets.right;
        environment->safe_insets[2] = g_host.safe_insets.bottom;
        environment->safe_insets[3] = g_host.safe_insets.left;
        split_display_insets(&g_host.system_bar_insets,
            environment->system_bar_insets, environment->system_gesture_insets);
    }
    environment->display_shape = g_host.display_shape;
    memcpy(environment->corner_radii, g_host.corner_radii,
           sizeof(environment->corner_radii));
    portEXIT_CRITICAL(&g_process_state_lock);
    pxa_window_configuration_t config;
    if (g_host.activation.services.window != NULL && component != PXA_COMPONENT_INVALID &&
        pxa_window_get_configuration(g_host.activation.services.window, component, &config) == PXA_STATUS_OK) {
        if (config.status_bar_mode != PXA_WINDOW_BAR_VISIBLE)
            environment->system_bar_insets[0] = 0;
#if !CONFIG_PXSYS_REFERENCE_UI_NAVIGATION_GESTURES
        if (config.navigation_bar_mode != PXA_WINDOW_BAR_VISIBLE)
            environment->system_bar_insets[2] = 0;
#endif
    }
}

static void apply_window_insets(const pxa_window_insets_t *safe_insets,
                                const pxa_window_insets_t *system_bar_insets) {
    pxa_ui_environment_t environment;
    portENTER_CRITICAL(&g_process_state_lock);
    if (safe_insets != NULL) g_host.safe_insets = *safe_insets;
    if (system_bar_insets != NULL) g_host.system_bar_insets = *system_bar_insets;
    g_host.window_insets_valid = 1;
    portEXIT_CRITICAL(&g_process_state_lock);
    /* Keep the Guest's last viewport while the desktop owns the display.
     * Foreground configuration schedules a refresh after restoring rotation. */
    if (!g_host.window_orientation_foreground ||
        g_host.activation.services.ui == NULL ||
        g_host.activation.ui_component == PXA_COMPONENT_INVALID ||
        pxa_ui_get_environment(g_host.activation.services.ui,
                               g_host.activation.ui_component,
                               PXA_UI_PRIMARY_SURFACE, &environment) !=
            PXA_STATUS_OK)
        return;
    read_display_environment(&environment, g_host.activation.ui_component);
    (void)pxa_ui_update_environment(g_host.activation.services.ui,
                                    g_host.activation.ui_component,
                                    &environment);
    drain_active_events();
}

static void update_ui_resource_pressure(void) {
    size_t total;
    size_t available;
    size_t largest;
    pxa_ui_pressure_t pressure = PXA_UI_PRESSURE_NORMAL;
    if (g_host.activation.services.ui == NULL ||
        g_host.activation.ui_component == PXA_COMPONENT_INVALID) return;
    total = heap_caps_get_total_size(MALLOC_CAP_SPIRAM);
    available = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
    largest = heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM);
    if (total == 0) return;
    if (available < total / 16u ||
        largest < PXA_ESP_HOST_UI_TRANSACTION_BYTES / 4u)
        pressure = PXA_UI_PRESSURE_CRITICAL;
    else if (available < total / 8u ||
             largest < PXA_ESP_HOST_UI_TRANSACTION_BYTES)
        pressure = PXA_UI_PRESSURE_CONSTRAINED;
    if (pxa_ui_set_pressure(g_host.activation.services.ui, g_host.activation.ui_component, pressure) ==
        PXA_STATUS_OK) drain_active_events();
}

static void post_tick(uint8_t slot, uint32_t generation,
                      uint64_t timestamp_us) {
    uint8_t payload[8];
    uint32_t component_value;
    pxa_component_t component;
    portENTER_CRITICAL(&g_clock_slots_lock);
    if (!pxa_host_clock_slots_consume(&g_host.clock_slots, slot, generation,
                                      &component_value)) {
        portEXIT_CRITICAL(&g_clock_slots_lock);
        return;
    }
    portEXIT_CRITICAL(&g_clock_slots_lock);
    rearm_clock_timer();
    component = (pxa_component_t)component_value;
    pxa_write_u64(payload, timestamp_us);
    (void)pxa_event_post_message(g_host.activation.runtime, component,
        PXA_CLOCK_SERVICE_ID, PXA_CLOCK_TICK, 0,
        (pxa_bytes_t){payload, sizeof(payload)}, 0, UINT64_C(0x000400008001));
    drain_active_events();
}

static void stop_active_after_back(void) {
    if (g_host.activation.services.scheduler != NULL && g_host.activation.coordinator != NULL &&
        (pxa_scheduler_has_pending(g_host.activation.services.scheduler) || has_active_jobs())) {
        const pxa_component_t main_component = g_host.activation.active_component;
        (void)pxa_activation_deactivate(
            g_host.activation.coordinator, (pxa_bytes_t){(const uint8_t *)"main", 4},
            PXA_STOP_NORMAL);
        clear_component_timer_slots(main_component);
        untrack_active_component(main_component);
        release_window_orientation();
        pxa_lvgl_ui_reset(g_host.ui_adapter);
        g_host.activation.active_component = PXA_COMPONENT_INVALID;
        g_host.activation.active_instance_id = 0;
        publish_main_stopped();
        clear_pointer_mailbox();
        return;
    }
    stop_active(PXA_STOP_NORMAL);
}

static void begin_graceful_stop(pxa_stop_reason_t reason,
                                uint8_t after_back, uint32_t timeout_ms) {
    native_move_cancel();native_file_cancel();
    if (g_host.graceful_stop_active) {
        if (reason == PXA_STOP_SHUTDOWN) {
            g_host.graceful_stop_reason = PXA_STOP_SHUTDOWN;
            g_host.graceful_stop_after_back = 0;
            if (g_host.deferred_launch_identity[0] != '\0')
                notify_runtime_event(PXA_HOST_RUNTIME_START_FAILED,
                                     g_host.deferred_launch_identity, 0,
                                     PXA_STOP_NORMAL);
            g_host.deferred_launch_identity[0] = '\0';
        }
        return;
    }
    g_host.graceful_stop_active = 1;
    g_host.graceful_stop_after_back = after_back;
    g_host.graceful_stop_reason = reason;
    g_host.shutdown_deadline_us = host_now_us(NULL) +
                                  (uint64_t)timeout_ms * UINT64_C(1000);
    portENTER_CRITICAL(&g_process_state_lock);
    g_host.ui_foreground_requested = 0;
    portEXIT_CRITICAL(&g_process_state_lock);
    if (after_back && g_host.activation.active_instance_id != 0)
        notify_runtime_event(PXA_HOST_RUNTIME_CLOSING,
                             g_host.activation.active_identity,
                             g_host.activation.active_instance_id, reason);
}

/* Delivers queued events until the reliable Back request reaches the main
 * component, then applies the Window service's handled/default-close rule. */
static int dispatch_back_request(uint8_t *close_requested) {
    pxa_wamr_event_result_t result;
    pxa_message_view_t event;
    pxa_status_t status;
    uint8_t attempt;
    if (close_requested == NULL || g_host.activation.services.window == NULL ||
        g_host.activation.active_component == PXA_COMPONENT_INVALID) {
        return 0;
    }
    status = pxa_window_queue_back(g_host.activation.services.window, g_host.activation.active_component);
    if (status != PXA_STATUS_OK) return 0;
    for (attempt = 0; attempt < PXA_ESP_HOST_BACK_EVENT_DRAIN_LIMIT;
         ++attempt) {
        status = pxa_wamr_engine_deliver_event_result(
            g_host.engine, g_host.activation.runtime, g_host.activation.active_component, &result);
        if (status != PXA_STATUS_OK) {
            if (!event_delivery_deferred(status, &result)) {
                fault_active_component(g_host.activation.active_component, status);
                return -1;
            }
            /* Keep a queued Back request from closing the app when its
             * transient Guest buffer cannot be allocated yet. */
            if (status == PXA_STATUS_RESOURCE_LIMIT) return -1;
            return 0;
        }
        (void)pxa_ipc_flush(g_host.activation.services.ipc);
        if (result.service != PXA_WINDOW_SERVICE_ID ||
            result.opcode != PXA_WINDOW_BACK_REQUESTED) {
            continue;
        }
        memset(&event, 0, sizeof(event));
        event.service = result.service;
        event.opcode = result.opcode;
        event.request_token = result.request_token;
        event.payload.size = result.payload_size;
        status = pxa_window_resolve_event_result(&event, result.guest_result,
                                                 close_requested);
        if (status != PXA_STATUS_OK) {
            fault_active_component(g_host.activation.active_component, status);
            return -1;
        }
        return 1;
    }
    ESP_LOGW(PXA_ESP_HOST_TAG, "Back event did not reach active component");
    return 0;
}

static void post_back(void) {
    uint8_t close_requested = 1;
    int dispatched;
    if (g_host.activation.active_component == PXA_COMPONENT_INVALID) return;
    if (pxa_esp_fs_roots_back(g_host.activation.services.fs_roots)) return;
    dispatched = dispatch_back_request(&close_requested);
    if (dispatched < 0 || (dispatched > 0 && !close_requested)) return;
    begin_graceful_stop(PXA_STOP_NORMAL, 1, 1200);
}

static void apply_active_permission(uint16_t permission_index, bool granted) {
    pxa_status_t status;
    pxa_component_t affected[4];
    size_t count = 0;
    size_t index;
    if (g_host.activation.services.permission == NULL ||
        permission_index >= g_host.activation.services.declaration_count) {
        return;
    }
    if (granted) {
        status = pxa_permission_set(
            g_host.activation.services.permission, g_host.activation.services.declarations[permission_index].name,
            g_host.activation.services.declarations[permission_index].scope,
            PXA_PERMISSION_ALLOW);
    } else {
        status = pxa_permission_revoke(
            g_host.activation.services.permission, g_host.activation.services.declarations[permission_index].name,
            g_host.activation.services.declarations[permission_index].scope, affected,
            sizeof(affected) / sizeof(affected[0]), &count);
    }
    if (status != PXA_STATUS_OK) {
        ESP_LOGW(PXA_ESP_HOST_TAG,
                 "Active permission update failed: index=%u status=%d",
                 (unsigned)permission_index, (int)status);
        (void)pxa_esp_package_store_refresh_permission_summary_with_storage(
            g_host.activation.active_identity,g_host.activation.app_storage);
        pxa_esp_ui_shell_refresh_apps();
        return;
    }
    (void)pxa_esp_package_store_refresh_permission_summary_with_storage(
        g_host.activation.active_identity,g_host.activation.app_storage);
    pxa_esp_ui_shell_refresh_apps();
    for (index = 0; index < count && index < sizeof(affected) / sizeof(affected[0]);
         ++index) {
        if (!drain_events(affected[index])) break;
    }
}

static void complete_runtime_permission_prompt(uint32_t prompt_id,
                                                bool granted,uint8_t install_choice) {
    pxa_esp_host_permission_prompt_t pending;
    pxa_status_t status;
    if(g_native_file && g_native_file->prompt_id==prompt_id) {
        native_file_decide(granted,install_choice);return;
    }
    if(g_native_move && g_native_move->prompt_id==prompt_id) {
        native_move_decide(granted,install_choice);return;
    }
    if (g_store_result.prompt_id == prompt_id) {
        char identity[PXA_ESP_PACKAGE_ID_BYTES];
        snprintf(identity, sizeof(identity), "%s", g_store_result.identity);
        pxa_esp_ui_shell_dismiss_store_result(prompt_id);
        pxa_esp_surface_runtime_modal_leave();
        memset(&g_store_result, 0, sizeof(g_store_result));
        /* The system task manager must create the app page and foreground
         * instance before activating its runtime, just like a launcher tap. */
        if (granted && identity[0] != '\0' &&
            !pxa_host_request_launch(identity))
            ESP_LOGW(PXA_ESP_HOST_TAG,
                     "Unable to open installed Package: %s", identity);
        return;
    }
    if (g_store_install != NULL && g_store_install->prompt_id == prompt_id) {
        pxa_esp_ui_shell_dismiss_install_prompt(prompt_id);
        pxa_esp_surface_runtime_modal_leave();
        g_store_install->prompt_id = 0;
        if(install_choice) {
            const size_t app=(install_choice-1)&7u,media=(install_choice-1)>>3;
            if(app>=g_store_install->placement.count ||
                (g_store_install->placement.requires_resources?
                    media>=g_store_install->placement.media_count || !(g_store_install->placement.media_fit[app]&(1u<<media)):
                    media!=0))granted=false;
            else {g_store_install->placement.selected=app;g_store_install->placement.media_selected=media;}
        }
        g_store_install->approved = granted &&
            g_host.activation.runtime != NULL &&
            g_store_install->instance_id == g_host.activation.active_instance_id &&
            pxa_request_commit(g_host.activation.runtime,
                               g_store_install->component,
                               g_store_install->request_token) == PXA_STATUS_OK;
        xTaskNotifyGive(g_store_install->worker);
        return;
    }
    if (g_store_uninstall.prompt_id == prompt_id) {
        const uint32_t component = g_store_uninstall.component;
        const pxa_request_token_t request_token = g_store_uninstall.request_token;
        const uint64_t instance_id = g_store_uninstall.instance_id;
        char identity[PXA_ESP_PACKAGE_ID_BYTES];
        char name[PXA_ESP_PACKAGE_NAME_BYTES];
        snprintf(identity, sizeof(identity), "%s", g_store_uninstall.identity);
        snprintf(name, sizeof(name), "%s", g_store_uninstall.name);
        pxa_esp_ui_shell_dismiss_permission_prompt(prompt_id);
        pxa_esp_surface_runtime_modal_leave();
        memset(&g_store_uninstall, 0, sizeof(g_store_uninstall));
        if (g_host.activation.runtime != NULL &&
            instance_id == g_host.activation.active_instance_id &&
            pxa_request_is_active(g_host.activation.runtime, component,
                                  request_token)) {
            status = PXA_STATUS_DENIED;
            if (granted) {
                status = pxa_request_commit(g_host.activation.runtime,
                                            component, request_token);
                if (status == PXA_STATUS_OK)
                    status = pxa_host_manage_app(PXA_HOST_APP_ACTION_UNINSTALL, identity) ?
                             PXA_STATUS_OK : PXA_STATUS_IO_ERROR;
            }
            (void)pxa_request_complete(g_host.activation.runtime, component,
                                       request_token, status, NULL, 0);
            if (status == PXA_STATUS_OK) {
                show_store_result(true, name, identity);
            }
        }
        return;
    }
    if (g_host.activation.permission_prompt.prompt_id == 0 ||
        g_host.activation.permission_prompt.prompt_id != prompt_id ||
        g_host.activation.services.permission == NULL) {
        return;
    }
    pending = g_host.activation.permission_prompt;
    memset(&g_host.activation.permission_prompt, 0, sizeof(g_host.activation.permission_prompt));
    status = pxa_permission_prompt_complete(
        g_host.activation.services.permission, pending.component, pending.request_token,
        granted ? PXA_PERMISSION_ALLOW : PXA_PERMISSION_DENY);
    if (status == PXA_STATUS_OK) {
        (void)pxa_esp_package_store_refresh_permission_summary_with_storage(
            g_host.activation.active_identity,g_host.activation.app_storage);
        if (drain_events(pending.component)) {
            ESP_LOGI(PXA_ESP_HOST_TAG,
                     "Runtime permission %s: prompt=%u",
                     granted ? "granted" : "denied", (unsigned)prompt_id);
        }
    } else if (status != PXA_STATUS_NOT_FOUND && status != PXA_STATUS_BAD_STATE) {
        ESP_LOGW(PXA_ESP_HOST_TAG,
                 "Runtime permission completion failed: prompt=%u status=%d",
                 (unsigned)prompt_id, (int)status);
        /* The dialog is already dismissed. A failed policy write leaves
         * the request pending so a Host can retry. Resolve it without an
         * authority here so the app can offer its own retry. */
        if (granted && pxa_permission_prompt_complete(
                g_host.activation.services.permission, pending.component,
                pending.request_token, PXA_PERMISSION_DENY) == PXA_STATUS_OK) {
            (void)drain_events(pending.component);
        }
    }
    pxa_esp_surface_runtime_modal_leave();
}

/* Keep infrequent approval/completion locals out of run(), whose frame can
 * remain underneath a native Guest loop for its entire session. */
static __attribute__((noinline)) void handle_store_install_event(pxa_esp_store_job_t *job,
                                        uint8_t phase, uint64_t downloaded_bytes) {
    if (job == NULL || job != g_store_install) return;
    if(phase==5u) {prepare_store_install_commit(job);return;}
    if (phase == 4u) {
        uint8_t payload[24];
        if (g_host.activation.runtime == NULL ||
            job->instance_id != g_host.activation.active_instance_id ||
            !pxa_request_is_active(g_host.activation.runtime, job->component,
                                   job->request_token)) return;
        pxa_write_u64(payload, job->request_token);
        pxa_write_u64(payload + 8, downloaded_bytes);
        pxa_write_u64(payload + 16, job->total_bytes?job->total_bytes:job->size);
        (void)pxa_event_post_message(
            g_host.activation.runtime, job->component,
            PXA_STORE_INSTALL_SERVICE_ID, PXA_STORE_DOWNLOAD_PROGRESS, 0,
            (pxa_bytes_t){payload, sizeof(payload)}, 0,
            ((uint64_t)PXA_STORE_INSTALL_SERVICE_ID << 32) |
                PXA_STORE_DOWNLOAD_PROGRESS);
        return;
    }
    if(phase==3u) {
        pxa_esp_store_download_entry_t *entry=store_download_free();
        bool saved=false;
        if(entry && g_host.activation.runtime && job->instance_id==g_host.activation.active_instance_id &&
            pxa_esp_store_cache_name_valid(job->filename)) {
            memset(entry,0,sizeof(*entry));
            memcpy(entry->filename,job->filename,sizeof(entry->filename));
            snprintf(entry->app_id,sizeof(entry->app_id),"%s",job->app_id);
            snprintf(entry->owner,sizeof(entry->owner),"%s",g_host.activation.active_identity);
            entry->epoch=job->cache_epoch;entry->size=job->size;
            memcpy(entry->digest,job->digest,32);memcpy(entry->publisher,job->preview.publisher_root,32);
            saved=pxa_esp_store_cache_save(entry)==PXA_STATUS_OK;
        }
        if(!saved) {
            if(entry) {
                if(entry->filename[0])(void)pxa_esp_store_cache_remove(entry);
                memset(entry,0,sizeof(*entry));
            }
            job->keep_file=0;job->status=PXA_STATUS_IO_ERROR;
        }
        xTaskNotifyGive(job->worker);return;
    }
    if(phase==1u) {
        if(!g_host.activation.runtime || job->instance_id!=g_host.activation.active_instance_id ||
            !pxa_request_is_active(g_host.activation.runtime,job->component,job->request_token) ||
            g_host.activation.permission_prompt.prompt_id) {
            job->approved=0;xTaskNotifyGive(job->worker);return;
        }
        pxa_esp_ui_install_prompt_t *placement=heap_caps_calloc(1,sizeof(*placement),MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
        if(!placement) {job->approved=0;xTaskNotifyGive(job->worker);return;}
        placement->prompt_id=++g_host.next_permission_prompt_id;
        if(!placement->prompt_id)placement->prompt_id=++g_host.next_permission_prompt_id;
        install_prompt_fill(placement,&job->preview,&job->placement,0);
        placement->download_only=job->separate==1;
        job->prompt_id=placement->prompt_id;pxa_esp_surface_runtime_modal_enter();
        if(!pxa_esp_ui_shell_post_install_prompt(placement)) {
            job->prompt_id=0;pxa_esp_surface_runtime_modal_leave();job->approved=0;xTaskNotifyGive(job->worker);
        }
        free(placement);return;
    }
    if(job->prompt_id) {
        pxa_esp_ui_shell_dismiss_install_prompt(job->prompt_id);pxa_esp_surface_runtime_modal_leave();
    }
    g_store_install = NULL;
    if(job->separate==2 && !job->keep_file) {
        for(size_t i=0;i<PXA_ESP_STORE_DOWNLOAD_SLOTS;++i)if(!strcmp(g_store_downloads[i].filename,job->filename)) {
            (void)pxa_esp_store_cache_remove(&g_store_downloads[i]);memset(&g_store_downloads[i],0,sizeof(g_store_downloads[i]));
        }
    }
    if(job->self_update) {
        if(job->status==PXA_STATUS_OK)
            show_store_result(false,job->preview.name,job->preview.id);
        else if(job->status!=PXA_STATUS_CANCELLED)
            pxa_esp_ui_shell_post_toast(pxa_esp_host_locale_is_chinese()?
                "商城更新失败，请重新打开商城重试":"Store update failed. Reopen the Store to retry.",3600);
    } else if (g_host.activation.runtime != NULL &&
        job->instance_id == g_host.activation.active_instance_id &&
        pxa_request_is_active(g_host.activation.runtime, job->component,
                              job->request_token)) {
        (void)pxa_request_complete(g_host.activation.runtime, job->component,
                                   job->request_token, job->status,
                                   job->separate == 1u && job->status == PXA_STATUS_OK ?
                                       job->filename : NULL,
                                   job->separate == 1u && job->status == PXA_STATUS_OK ?
                                       strlen(job->filename) : 0u);
        if (job->separate != 1u && job->status == PXA_STATUS_OK)
            show_store_result(false, job->preview.name, job->preview.id);
    }
    free(job);
}

static void maintain_scheduler(void) {
    pxa_scheduler_entry_t *due = NULL;
    size_t due_count = 0;
    size_t index;
    pxa_status_t due_status;
    if (g_host.activation.services.scheduler == NULL ||
        g_host.activation.coordinator == NULL) {
        return;
    }
    maintain_jobs();
    due_status = pxa_scheduler_take_due(g_host.activation.services.scheduler,
                                        NULL, 0, &due_count);
    if (due_status != PXA_STATUS_OK || due_count != 0) {
        if (due_status != PXA_STATUS_RESOURCE_LIMIT || due_count == 0 ||
            due_count > SIZE_MAX / sizeof(*due) ||
            (due = (pxa_scheduler_entry_t *)esp_alloc(
                 due_count * sizeof(*due))) == NULL ||
            pxa_scheduler_take_due(g_host.activation.services.scheduler, due,
                                   due_count, &due_count) != PXA_STATUS_OK) {
            if (due_status != PXA_STATUS_OK &&
                due_status != PXA_STATUS_RESOURCE_LIMIT) {
                ESP_LOGW(PXA_ESP_HOST_TAG,
                         "Work due scan failed: status=%d", (int)due_status);
            } else if (due_count != 0) {
                ESP_LOGE(PXA_ESP_HOST_TAG,
                         "Work due entries could not be allocated or claimed: count=%u",
                         (unsigned)due_count);
            }
            free(due);
            return;
        }
    }
    for (index = 0; index < due_count; ++index) {
        uint8_t config[PXA_WAMR_ENGINE_MAX_CONFIG_BYTES];
        size_t config_size = 0;
        char component_id[65];
        size_t component_size = due[index].component_id_size;
        pxa_component_t job_component = PXA_COMPONENT_INVALID;
        uint64_t job_instance;
        int job_slot;
        pxa_status_t activation_status;
        if (component_size >= sizeof(component_id)) continue;
        memcpy(component_id, due[index].component_id, component_size);
        component_id[component_size] = '\0';
        job_slot = job_component_slot(
            (pxa_bytes_t){(const uint8_t *)component_id, component_size});
        if (job_slot < 0 ||
            g_host.activation.active_jobs[job_slot] !=
                PXA_COMPONENT_INVALID) {
            ESP_LOGW(PXA_ESP_HOST_TAG,
                     "Work deferred: id=%u component=%s is unavailable",
                     (unsigned)due[index].id, component_id);
            defer_work(&due[index]);
            continue;
        }
        job_instance = allocate_instance_id();
        {
            const uint64_t now_ms = host_clock_ms(NULL);
            if (now_ms > UINT64_MAX - due[index].max_execution_ms ||
                pxa_scheduler_encode_start_config(
                    &due[index], now_ms + due[index].max_execution_ms, config,
                    sizeof(config), &config_size) != PXA_STATUS_OK) {
                ESP_LOGE(PXA_ESP_HOST_TAG,
                         "Work start config failed: id=%u component=%s",
                         (unsigned)due[index].id, component_id);
                defer_work(&due[index]);
                continue;
            }
            g_host.activation.job_stop_at_ms[job_slot] =
                now_ms + due[index].max_execution_ms;
        }
        if (pxa_wamr_engine_set_config(
                g_host.engine, job_instance,
                (pxa_bytes_t){config, config_size}) != PXA_STATUS_OK) {
            ESP_LOGW(PXA_ESP_HOST_TAG,
                     "Work deferred: id=%u component=%s configuration failed",
                     (unsigned)due[index].id, component_id);
            defer_work(&due[index]);
            continue;
        }
        g_host.activation.active_work[job_slot] = due[index];
        g_host.activation.work_result[job_slot] = 0;
        g_host.activation.activating_job_slot = (int16_t)job_slot;
        activation_status = activate_component_profiled(
            (pxa_bytes_t){(const uint8_t *)component_id, component_size},
            job_instance, &job_component);
        if (activation_status != PXA_STATUS_OK) {
            g_host.activation.activating_job_slot = -1;
            g_host.activation.job_stop_at_ms[job_slot] = 0;
            memset(&g_host.activation.active_work[job_slot], 0,
                   sizeof(g_host.activation.active_work[job_slot]));
            g_host.activation.work_result[job_slot] = 0;
            ESP_LOGW(PXA_ESP_HOST_TAG,
                     "Work deferred: id=%u component=%s activation status=%d",
                     (unsigned)due[index].id, component_id,
                     (int)activation_status);
            defer_work(&due[index]);
            continue;
        }
        g_host.activation.activating_job_slot = -1;
        if (!track_active_component(job_component)) {
            (void)pxa_activation_deactivate(
                g_host.activation.coordinator,
                (pxa_bytes_t){(const uint8_t *)component_id, component_size},
                PXA_STOP_NORMAL);
            g_host.activation.job_stop_at_ms[job_slot] = 0;
            memset(&g_host.activation.active_work[job_slot], 0,
                   sizeof(g_host.activation.active_work[job_slot]));
            g_host.activation.work_result[job_slot] = 0;
            ESP_LOGW(PXA_ESP_HOST_TAG,
                     "Work deferred: id=%u component=%s tracking failed",
                     (unsigned)due[index].id, component_id);
            defer_work(&due[index]);
            continue;
        }
        g_host.activation.active_jobs[job_slot] = job_component;
        ESP_LOGI(PXA_ESP_HOST_TAG,
                 "Work started: id=%u component=%s attempt=%u",
                 (unsigned)due[index].id, component_id,
                 (unsigned)due[index].attempt);
    }
    free(due);
    drain_active_events();
    maintain_jobs();
    if (g_host.activation.active_component == PXA_COMPONENT_INVALID &&
        !has_active_jobs() &&
        !pxa_scheduler_has_pending(g_host.activation.services.scheduler)) {
        stop_active(PXA_STOP_NORMAL);
    }
}

/* Lifecycle transitions are level-triggered, not allocated commands. A full
 * command queue can delay them but cannot lose the latest state. Clock gating
 * happens before the Guest notification and does not pause Work components. */
static void sync_ui_lifecycle(void) {
    uint8_t effective;
    uint8_t requested;
    uint8_t interactive;
    uint8_t payload;
    pxa_status_t status;
    pxa_component_t component = g_host.activation.active_component;
    if (component == PXA_COMPONENT_INVALID || g_host.activation.runtime == NULL) {
        release_window_orientation();
        return;
    }
    portENTER_CRITICAL(&g_process_state_lock);
    requested = g_host.ui_foreground_requested;
    interactive = g_host.display_interactive;
    portEXIT_CRITICAL(&g_process_state_lock);
    effective = requested && interactive;
    /* Home restores the system direction; resuming the task reapplies its
     * retained preference. Display sleep alone must not change direction. */
    if (!requested) {
        release_window_orientation();
    } else if (!g_host.window_orientation_foreground) {
        pxa_window_configuration_t configuration;
        if (pxa_window_get_configuration(g_host.activation.services.window,
                component, &configuration) == PXA_STATUS_OK)
            (void)apply_guest_window_configuration(&configuration, 1);
    }
    if (g_host.lifecycle_effective != effective) {
        const pxa_component_t foreground = effective ? component : PXA_COMPONENT_INVALID;
        pxa_video_service_set_foreground(g_host.activation.services.video, foreground);
        pxa_haptics_service_set_foreground(g_host.activation.services.haptics, foreground);
#if PXA_GUEST_BLUETOOTH
        pxa_bluetooth_service_set_foreground(g_host.activation.services.bluetooth, foreground);
#endif
#if PXA_ENABLE_PERIPHERALS
        pxa_peripherals_service_set_foreground(g_host.activation.services.peripherals, foreground);
#endif
#if PXA_ENABLE_VOICE_TRIGGER
        pxa_vt_service_set_foreground(g_host.activation.services.voice_trigger, foreground);
#endif
        portENTER_CRITICAL(&g_clock_slots_lock);
        pxa_host_clock_slots_pause_component(&g_host.clock_slots, component,
                                              !effective, host_now_us(NULL));
        portEXIT_CRITICAL(&g_clock_slots_lock);
        rearm_clock_timer();
        pxa_esp_audio_set_suspended(!effective);
        if (!effective) pxa_esp_ime_suspend();
        g_host.lifecycle_effective = effective;
        ESP_LOGI(PXA_ESP_HOST_TAG,
                 "UI lifecycle: component=%u foreground=%u requested=%u display_interactive=%u",
                 (unsigned)component, (unsigned)effective,
                 (unsigned)requested, (unsigned)interactive);
    }
    if (g_host.lifecycle_delivered == effective) return;
    payload = effective ? PXA_HOST_SYSTEM_LIFECYCLE_FOREGROUND
                        : PXA_HOST_SYSTEM_LIFECYCLE_BACKGROUND;
    status = pxa_event_post_message(
        g_host.activation.runtime, component, PXA_HOST_SYSTEM_SERVICE_ID,
        PXA_HOST_SYSTEM_LIFECYCLE_EVENT, 0,
        (pxa_bytes_t){&payload, sizeof(payload)}, 1, 0);
    if (status == PXA_STATUS_OK) {
        g_host.lifecycle_delivered = effective;
        g_host.controller_state.valid = 0;
        /* A main-loop event callback can retain this call until the app exits.
         * Remove launch chrome before dispatch, so it cannot cover the running
         * app and intercept all pointer input for that entire lifetime. */
        /* The UI shell copies the identity before returning. No snapshot
         * needs to stay on this stack across drain_active_events(). */
        if (effective) pxa_esp_ui_shell_dismiss_app_launch(g_host.activation.active_identity);
        drain_active_events();
    }
}

/* Snapshot storage is needed only for the readiness query, never across
 * Guest event dispatch or the next application's retained native loop. */
static __attribute__((noinline)) int graceful_stop_ready(void) {
    pxa_component_snapshot_t snapshot;
    if(g_host.activation.active_component==PXA_COMPONENT_INVALID || !g_host.activation.runtime)return 1;
    return g_host.lifecycle_delivered==PXA_HOST_SYSTEM_LIFECYCLE_BACKGROUND &&
        pxa_component_snapshot(g_host.activation.runtime,g_host.activation.active_component,&snapshot)==PXA_STATUS_OK &&
        snapshot.pending_requests==0 && snapshot.queued_events==0;
}
static __attribute__((noinline)) void advance_graceful_stop(void) {
    char next_identity[PXA_ESP_HOST_MAX_APP_ID];
    pxa_stop_reason_t reason;
    uint8_t after_back;
    if (!g_host.graceful_stop_active) return;
    if (g_host.activation.active_component != PXA_COMPONENT_INVALID)
        drain_active_events();
    if (g_host.cooperative_exit_pending) return;
    const int ready=graceful_stop_ready();
    if (!ready && host_now_us(NULL) < g_host.shutdown_deadline_us) return;
    reason = g_host.graceful_stop_reason;
    after_back = g_host.graceful_stop_after_back;
    snprintf(next_identity, sizeof(next_identity), "%s",
             g_host.deferred_launch_identity);
    g_host.graceful_stop_active = 0;
    g_host.deferred_launch_identity[0] = '\0';
    if (g_host.activation.active_identity[0] != '\0') {
        if (after_back)
            stop_active_after_back();
        else
            stop_active(reason);
    }
    if (reason == PXA_STOP_SHUTDOWN) {
        portENTER_CRITICAL(&g_process_state_lock);
        g_host.shutdown_complete = 1;
        portEXIT_CRITICAL(&g_process_state_lock);
    }
    if (next_identity[0] != '\0' && !start_verified(next_identity)) {
        notify_runtime_event(PXA_HOST_RUNTIME_START_FAILED, next_identity, 0,
                             PXA_STOP_NORMAL);
    }
}

/* Native system editors use the same engine on demand, without a foreground
 * App, UI service workspace, frame/depth buffers or background worker task.
 * Keep their profile construction out of the retained App loop's frame. */
static __attribute__((noinline)) void maintain_native_ime_runtime(void) {
    if (g_host.activation.runtime == NULL && pxa_esp_ime_needs_runtime()) {
        pxa_status_t status=reset_runtime(1);
        if (status==PXA_STATUS_OK) status=initialize_engine(1);
        if (status==PXA_STATUS_OK) {
            const pxa_package_host_profile_t profile={
                .target={(const uint8_t *)PXA_ESP_HOST_TARGET,sizeof(PXA_ESP_HOST_TARGET)-1},
                .engine={(const uint8_t *)"wamr",4},
                .engine_abi={(const uint8_t *)PXSYS_WAMR_ENGINE_ABI,sizeof(PXSYS_WAMR_ENGINE_ABI)-1},
                .memory_model=PXA_MEMORY_WASM32};
            pxa_esp_ime_attach(g_host.activation.runtime,g_host.engine,&g_host.engine_ops,
                &profile,allocate_instance_id,post_command,wake_runtime_thread);
            g_host.ime_only_runtime=1;
        } else {
            ESP_LOGW(PXA_ESP_HOST_TAG,"Native IME runtime allocation failed: %d",status);
            g_host.ime_only_runtime=1;
            pxa_esp_ime_failed();
        }
    }
    if (g_host.ime_only_runtime && !pxa_esp_ime_active()) stop_active(PXA_STOP_NORMAL);
}

/* Execute native work while retaining the current WAMR call stack. No command
 * that can replace/destroy a runtime is removed from the queue here. The same
 * task resumes its outer owner loop after cancellation and performs teardown. */
static __attribute__((noinline)) int apply_pending_display_state(void) {
    pxa_ui_color_scheme_t color;pxa_window_insets_t safe,bars;
    uint32_t palette[PXA_UI_THEME_ROLE_COUNT];int handled=0;
    if(take_pending_color_scheme(&color)) {apply_color_scheme(color);handled=1;}
    if(take_pending_ui_palette(palette)) {apply_ui_palette(palette);handled=1;}
    if(take_pending_window_insets(&safe,&bars)) {apply_window_insets(&safe,&bars);handled=1;}
    return handled;
}
static pxa_status_t host_cooperate(void *context, pxa_component_t component,
                                   uint64_t deadline_us) {
    pxa_esp_host_command_t command;
    pxa_event_view_t event;
    pxa_status_t result = PXA_STATUS_OK;
    uint64_t started = host_now_us(NULL);
    (void)context;
    if (g_host.cooperative_active) return PXA_STATUS_BAD_STATE;
    if (component != g_host.activation.active_component || !g_host.activation.runtime) {
        cooperative_exit(PXA_STOP_POLICY);
        return PXA_STATUS_CANCELLED;
    }
    g_host.cooperative_active = 1;
    sync_ui_lifecycle();
    (void)apply_pending_display_state();
    (void)flush_ready_surface_releases();
    if (g_host.activation.services.assets) {
        (void)take_completion_ready(&g_assets_completion_ready);
        (void)pxa_assets_service_poll(g_host.activation.services.assets);
    }
    if (g_host.activation.services.audio) pxa_audio_service_poll(g_host.activation.services.audio);
    pxa_video_service_dispatch(g_host.activation.services.video);
    if (g_host.activation.services.storage) pxa_storage_service_poll(g_host.activation.services.storage);
    if (g_host.activation.services.fs) pxa_fs_service_poll(g_host.activation.services.fs);
    poll_sensors();
#if PXA_ENABLE_VOICE_TRIGGER
    if (g_host.activation.services.voice_trigger)
        (void)pxa_vt_service_poll(g_host.activation.services.voice_trigger, host_now_us(NULL));
#endif
    pxa_esp_fs_roots_poll(g_host.activation.services.fs_roots);
    if (take_completion_ready(&g_net_completion_ready)) drain_net_completions();
    (void)dispatch_pending_pointer();
    for (unsigned count = 0; count < 8; ++count) {
        pxa_stop_reason_t reason;
        if (xQueuePeek(g_host.queue, &command, 0) != pdTRUE) break;
        int policy = pxa_host_main_loop_command(&command,
            g_host.activation.package_instance_id, g_host.activation.active_instance_id,
            g_host.activation.active_identity, g_host.activation.permission_prompt.prompt_id,
            pxa_esp_ime_active(), &reason);
        if (policy == PXA_HOST_LOOP_EXIT) {
            cooperative_exit(reason);
            result = PXA_STATUS_CANCELLED;
            goto finished;
        }
        if (policy != PXA_HOST_LOOP_SKIP &&
            ((command.type == PXA_ESP_HOST_CMD_CONTROLLER &&
              !prepare_controller(&command)) ||
             (command.type == PXA_ESP_HOST_CMD_POINTER &&
              !prepare_pointer(&command.payload.pointer)))) break;
        if (xQueueReceive(g_host.queue, &command, 0) != pdTRUE) break;
        portENTER_CRITICAL(&g_process_state_lock);
        pxa_host_maintenance_clear(&g_host.maintenance_pending,
            (pxa_esp_host_command_type_t)command.type);
        portEXIT_CRITICAL(&g_process_state_lock);
        if (policy == PXA_HOST_LOOP_SKIP) {
            if (command.type == PXA_ESP_HOST_CMD_SCHEDULER_MAINTENANCE)
                mark_scheduler_maintenance_due();
            continue;
        }
        switch (command.type) {
        case PXA_ESP_HOST_CMD_MANAGE: management_execute(command.payload.manage); break;
        case PXA_ESP_HOST_CMD_INSTALL_FILE: native_file_prepare(command.payload.install_file);break;
        case PXA_ESP_HOST_CMD_MOVE_PACKAGE: native_move_prepare(command.payload.identity.identity);break;
        case PXA_ESP_HOST_CMD_MOVE_RESOURCES: native_resources_prepare(command.payload.identity.identity);break;
        case PXA_ESP_HOST_CMD_MOVE_DATA: move_data_complete(command.payload.move_data); break;
        case PXA_ESP_HOST_CMD_POINTER: break; /* Prepared before removal. */
        case PXA_ESP_HOST_CMD_UI_EVENT:
            post_ui_event(&command);
            pxa_host_ui_event_release_text(&command.payload.ui_event, free);
            break;
        case PXA_ESP_HOST_CMD_CONTROLLER: break; /* Prepared before removal. */
        case PXA_ESP_HOST_CMD_TICK:
            post_tick(command.payload.tick.slot, command.payload.tick.generation, host_now_us(NULL));
            break;
        case PXA_ESP_HOST_CMD_SYSTEM_COMPLETE:
            complete_system_request(command.payload.system_complete.response); break;
        case PXA_ESP_HOST_CMD_SYSTEM_EVENT:
            post_system_event(command.payload.system_event.event); break;
        case PXA_ESP_HOST_CMD_LEASE_MAINTENANCE: {
            pxa_component_t affected[2]; size_t affected_count = 0;
            if (g_host.activation.services.lease)
                (void)pxa_lease_revoke_expired(g_host.activation.services.lease,
                    affected, 2, &affected_count);
            break;
        }
        case PXA_ESP_HOST_CMD_NET_MAINTENANCE: drain_net_completions(); break;
        case PXA_ESP_HOST_CMD_WINDOW_MAINTENANCE:
            if (g_host.window_orientation_foreground)
                update_window_snapshot(component, NULL);
            update_ui_resource_pressure();
            break;
        case PXA_ESP_HOST_CMD_PERMISSION_DECISION:
            complete_runtime_permission_prompt(command.payload.permission_decision.prompt_id,
                command.payload.permission_decision.granted != 0,command.payload.permission_decision.install_choice); break;
        case PXA_ESP_HOST_CMD_PERMISSION_SET:
            apply_active_permission(command.payload.permission_set.permission_index,
                command.payload.permission_set.granted != 0); break;
        default: break; /* Drain/sensor need no extra work after the native pass. */
        }
        if (host_now_us(NULL) - started >= 8000) break;
    }
    /* A zero-time checkpoint must still periodically release the CPU to IDLE
     * and native workers during long CPU-only loading. No additional task. */
    uint64_t now = host_now_us(NULL);
    if (now - g_host.cooperative_idle_at >= 32000) {
        vTaskDelay(1);
        g_host.cooperative_idle_at = host_now_us(NULL);
    }
    if (pxa_event_peek(g_host.activation.runtime, component, &event) == PXA_STATUS_OK)
        goto finished;
    now = host_now_us(NULL);
    if (deadline_us && now < deadline_us) {
        uint64_t wait_us = deadline_us - now;
        if (wait_us > 8000) wait_us = 8000;
        uint64_t tick_us = (uint64_t)portTICK_PERIOD_MS * 1000u;
        TickType_t ticks = (TickType_t)((wait_us + tick_us - 1) / tick_us);
        /* Notifications are latched: a completion between the mailbox check
         * and this wait makes it return immediately, rather than losing wake. */
        (void)ulTaskNotifyTake(pdTRUE, cap_pointer_wait(ticks ? ticks : 1));
    }
finished:
    g_host.cooperative_active = 0;
    return result;
}

static void run(void) {
    pxa_esp_host_command_t command;
    uint64_t idle_at = host_now_us(NULL);
    for (;;) {
        if (g_host.cooperative_exit_pending) {
            pxa_stop_reason_t reason = g_host.cooperative_exit_reason;
            g_host.cooperative_exit_pending = 0;
            ESP_LOGI(PXA_ESP_HOST_TAG, "Main loop ended: reason=%u runtime_stack_min_free=%u bytes",
                (unsigned)reason, (unsigned)uxTaskGetStackHighWaterMark(NULL));
            stop_active(reason);
            continue;
        }
        int handled = 0;
        sync_ui_lifecycle();
        if (g_host.cooperative_exit_pending) continue;
#if PXA_ENABLE_VOICE_TRIGGER
        if (pxa_vt_service_active(g_host.activation.services.voice_trigger))
            drain_active_events();
#endif
        advance_graceful_stop();
        if (g_host.cooperative_exit_pending) continue;
        maintain_native_ime_runtime();
        pxa_esp_ime_pump();
        pxa_esp_ime_drain();
        if (pxa_esp_ime_loading()) handled=1;
        if(apply_pending_display_state())handled=1;
        if (flush_ready_surface_releases() > 0) {
            drain_active_events();
            handled = 1;
        }
        /* A pointer move can run guest code and build a full Canvas frame.
         * Handle only one here so a continuous drag cannot starve ticks or
         * system BACK requests waiting in the regular command queue. */
        if (dispatch_pending_pointer()) handled = 1;
        if (take_completion_ready(&g_assets_completion_ready)) {
            if (g_host.activation.runtime) (void)drain_active_events();
            handled = 1;
        }
        if (take_completion_ready(&g_net_completion_ready)) {
            drain_net_completions();
            handled = 1;
        }
        /* Guest delivery above can return because the native wait observed a
         * lifecycle command. Teardown must precede scheduler mutations and
         * removing that retained command from the queue in this iteration. */
        if (g_host.cooperative_exit_pending) continue;
        if (!pxa_esp_ime_loading() && take_scheduler_maintenance_due()) {
            maintain_scheduler();
            handled = 1;
        }
        if (g_host.cooperative_exit_pending) continue;
        const int command_available = xQueuePeek(g_host.queue, &command, 0) == pdTRUE;
        if (command_available &&
            ((command.type == PXA_ESP_HOST_CMD_CONTROLLER &&
              !prepare_controller(&command)) ||
             (command.type == PXA_ESP_HOST_CMD_POINTER &&
              !prepare_pointer(&command.payload.pointer)))) {
            /* A callback-mode app can free event slots here. A native-loop
             * app consumes them through its wait port instead. */
            drain_active_events();
            vTaskDelay(1);
            continue;
        }
        if (command_available && xQueueReceive(g_host.queue, &command, 0) == pdTRUE) {
            handled = 1;
            portENTER_CRITICAL(&g_process_state_lock);
            pxa_host_maintenance_clear(&g_host.maintenance_pending,
                (pxa_esp_host_command_type_t)command.type);
            portEXIT_CRITICAL(&g_process_state_lock);
            switch (command.type) {
            case PXA_ESP_HOST_CMD_MANAGE:
                management_execute(command.payload.manage);
                break;
            case PXA_ESP_HOST_CMD_INSTALL_FILE:
                native_file_prepare(command.payload.install_file);
                break;
            case PXA_ESP_HOST_CMD_MOVE_PACKAGE:
                native_move_prepare(command.payload.identity.identity);
                break;
            case PXA_ESP_HOST_CMD_MOVE_RESOURCES:
                native_resources_prepare(command.payload.identity.identity);
                break;
            case PXA_ESP_HOST_CMD_MOVE_DATA:
                move_data_complete(command.payload.move_data);
                break;
            case PXA_ESP_HOST_CMD_IME_INPUT:
                pxa_esp_ime_input(&command.payload.ime_input);
                pxa_esp_ime_pump(); pxa_esp_ime_drain();
                break;
            case PXA_ESP_HOST_CMD_START:
                native_move_cancel();native_file_cancel();
                ESP_LOGI(PXA_ESP_HOST_TAG, "Processing launch request: %s",
                         command.payload.identity.identity);
                if (g_host.graceful_stop_active &&
                    g_host.graceful_stop_reason == PXA_STOP_SHUTDOWN) {
                    notify_runtime_event(PXA_HOST_RUNTIME_START_FAILED,
                                         command.payload.identity.identity, 0,
                                         PXA_STOP_NORMAL);
                    break;
                }
                /* Native editors can hold an IME verification lease without
                 * a foreground App. Cancel it before package launch lookups. */
                pxa_esp_ime_suspend(); pxa_esp_ime_stop();
                if (g_host.activation.active_identity[0] != '\0' ||
                    g_host.graceful_stop_active) {
                    if (g_host.deferred_launch_identity[0] != '\0' &&
                        strcmp(g_host.deferred_launch_identity,
                               command.payload.identity.identity) != 0)
                        notify_runtime_event(
                            PXA_HOST_RUNTIME_START_FAILED,
                            g_host.deferred_launch_identity, 0,
                            PXA_STOP_NORMAL);
                    snprintf(g_host.deferred_launch_identity,
                             sizeof(g_host.deferred_launch_identity), "%s",
                             command.payload.identity.identity);
                    begin_graceful_stop(PXA_STOP_REPLACED, 0, 1200);
                    break;
                }
                if (!start_verified(command.payload.identity.identity)) {
                    ESP_LOGW(PXA_ESP_HOST_TAG, "Package launch failed: %s",
                             command.payload.identity.identity);
                    notify_runtime_event(PXA_HOST_RUNTIME_START_FAILED,
                                         command.payload.identity.identity, 0,
                                         PXA_STOP_NORMAL);
                }
                break;
            case PXA_ESP_HOST_CMD_BACK:
                if (command.payload.instance.instance_id != 0 &&
                    command.payload.instance.instance_id ==
                        g_host.activation.active_instance_id) {
                    post_back();
                }
                break;
            case PXA_ESP_HOST_CMD_POINTER:
                drain_active_events();
                break;
            case PXA_ESP_HOST_CMD_UI_EVENT:
                post_ui_event(&command);
                pxa_host_ui_event_release_text(&command.payload.ui_event, free);
                break;
            case PXA_ESP_HOST_CMD_CONTROLLER:
                drain_active_events();
                break;
            case PXA_ESP_HOST_CMD_STOP:
                if (command.payload.stop.host_instance_id != 0 &&
                    command.payload.stop.host_instance_id ==
                        g_host.activation.package_instance_id) {
                    begin_graceful_stop(command.payload.stop.reason, 0, 1200);
                }
                break;
            case PXA_ESP_HOST_CMD_SYSTEM_COMPLETE:
                complete_system_request(
                    command.payload.system_complete.response);
                break;
            case PXA_ESP_HOST_CMD_SYSTEM_EVENT:
                post_system_event(command.payload.system_event.event);
                break;
            case PXA_ESP_HOST_CMD_STORE_INSTALL:
                handle_store_install_event(command.payload.store_install.job,
                                           command.payload.store_install.phase,
                                           command.payload.store_install.downloaded_bytes);
                break;
            case PXA_ESP_HOST_CMD_TICK:
                /* The guest measures frame delta from delivery time. A tick
                 * held behind other work must not look like an on-time frame. */
                post_tick(command.payload.tick.slot,
                          command.payload.tick.generation,
                          host_now_us(NULL));
                break;
            case PXA_ESP_HOST_CMD_DRAIN:
                if (g_host.activation.active_component != PXA_COMPONENT_INVALID) {
                    drain_active_events();
                }
                break;
            case PXA_ESP_HOST_CMD_LEASE_MAINTENANCE: {
                pxa_component_t affected[2];
                size_t count = 0;
                if (g_host.activation.services.lease != NULL &&
                    pxa_lease_revoke_expired(
                        g_host.activation.services.lease, affected, 2, &count) ==
                        PXA_STATUS_OK) {
                    size_t index;
                    for (index = 0; index < count; ++index) {
                        if (!drain_events(affected[index])) break;
                    }
                }
                break;
            }
            case PXA_ESP_HOST_CMD_SENSOR_MAINTENANCE:
                poll_sensors();
                drain_active_events();
                break;
            case PXA_ESP_HOST_CMD_NET_MAINTENANCE: {
                drain_net_completions();
                break;
            }
            case PXA_ESP_HOST_CMD_WINDOW_MAINTENANCE:
                if (g_host.activation.active_component != PXA_COMPONENT_INVALID) {
                    if (g_host.window_orientation_foreground)
                        update_window_snapshot(g_host.activation.active_component, NULL);
                    update_ui_resource_pressure();
                    drain_active_events();
                }
                break;
            case PXA_ESP_HOST_CMD_PERMISSION_DECISION:
                complete_runtime_permission_prompt(
                    command.payload.permission_decision.prompt_id,
                    command.payload.permission_decision.granted != 0,command.payload.permission_decision.install_choice);
                break;
            case PXA_ESP_HOST_CMD_PERMISSION_SET:
                if (g_host.activation.active_identity[0] != '\0' &&
                    strcmp(g_host.activation.active_identity,
                           command.payload.permission_set.identity) == 0) {
                    apply_active_permission(
                        command.payload.permission_set.permission_index,
                        command.payload.permission_set.granted != 0);
                }
                break;
            case PXA_ESP_HOST_CMD_UNRESPONSIVE_STOP:
                if (g_host.activation.active_identity[0] != '\0' &&
                    strcmp(g_host.activation.active_identity,
                           command.payload.identity.identity) == 0) {
                    stop_active(PXA_STOP_NORMAL);
                }
                break;
            case PXA_ESP_HOST_CMD_SCHEDULER_MAINTENANCE:
                if (!pxa_esp_ime_loading()) maintain_scheduler();
                break;
            case PXA_ESP_HOST_CMD_SHUTDOWN:
                begin_graceful_stop(PXA_STOP_SHUTDOWN, 0,
                                    command.payload.shutdown.timeout_ms);
                break;
            default:
                break;
            }
        }
        if (handled) {
            /* Budget CPU ownership by elapsed time, as the native event port
             * already does. Sleeping after every input/timer/maintenance
             * command serializes a burst into N scheduler ticks even when
             * those commands do almost no work. Still block periodically so
             * lower-priority IDLE runs and services the task watchdog. */
            if (host_now_us(NULL) - idle_at >= 32000) {
                vTaskDelay(1);
                idle_at = host_now_us(NULL);
            }
        } else {
            const TickType_t wait =
#if PXA_ENABLE_VOICE_TRIGGER
                pxa_vt_service_active(g_host.activation.services.voice_trigger)
                    ? pdMS_TO_TICKS(20) :
#endif
                g_host.graceful_stop_active || g_host.window_orientation_restore_pending ||
                    (g_host.activation.active_component !=
                         PXA_COMPONENT_INVALID &&
                     g_host.lifecycle_delivered !=
                         g_host.lifecycle_effective)
                    ? pdMS_TO_TICKS(50)
                    : portMAX_DELAY;
            (void)ulTaskNotifyTake(pdTRUE, cap_pointer_wait(wait));
            /* The wait may be satisfied immediately by a latched notify.
             * Keep the elapsed budget rather than assuming IDLE ran. */
        }
    }
}

static void *thread_main(void *arg) {
    (void)arg;
    portENTER_CRITICAL(&g_process_state_lock);
    g_host.runtime_task = xTaskGetCurrentTaskHandle();
    portEXIT_CRITICAL(&g_process_state_lock);
    ESP_LOGI(PXA_ESP_HOST_TAG,
             "Runtime task started: core=%d affinity=%d priority=%d stack=%u bytes",
             (int)xPortGetCoreID(), (int)CONFIG_PXA_RUNTIME_TASK_AFFINITY,
             (int)CONFIG_PXA_RUNTIME_TASK_PRIORITY,
             (unsigned)runtime_task_stack_size());
    /* Start after the shell's first frame and reuse the existing internal
     * stack. Catalog readers stay out until discovery has authenticated the
     * homes and resolved duplicate identities. */
    pxa_port_prepare_catalog_storage();
    const bool catalog_discovered = pxa_esp_package_store_discover();
    if (catalog_discovered) {
        size_t recovered=0,pending=0;
        pxa_status_t status=pxa_esp_package_store_recover_transfers(&recovered,&pending);
        if(status!=PXA_STATUS_OK || recovered || pending)
            ESP_LOGI(PXA_ESP_HOST_TAG,"Transfer bootstrap: recovered=%u pending=%u status=%ld stack_free=%uB",
                (unsigned)recovered,(unsigned)pending,(long)status,(unsigned)uxTaskGetStackHighWaterMark(NULL));
        pxa_esp_package_store_sync_builtins();
    }
    pxa_host_catalog_bootstrapped(catalog_discovered);
    if(catalog_discovered)pxa_esp_card_apps_start();
    ESP_LOGI(PXA_ESP_HOST_TAG,
             "Package bootstrap stack: min_free=%u bytes",
             (unsigned)(uxTaskGetStackHighWaterMark(NULL) *
                        sizeof(StackType_t)));
    run();
    portENTER_CRITICAL(&g_process_state_lock);
    g_host.runtime_task = NULL;
    portEXIT_CRITICAL(&g_process_state_lock);
    return NULL;
}

static int start_runtime_thread(void) {
    esp_pthread_cfg_t previous = esp_pthread_get_default_config();
    esp_pthread_cfg_t config = esp_pthread_get_default_config();
    esp_err_t config_status;
    int create_status = -1;

    /* esp_pthread_get_cfg() returns NOT_FOUND when this task has no override;
     * in that case `previous` already contains the effective defaults. */
    (void)esp_pthread_get_cfg(&previous);
    config.stack_size = runtime_task_stack_size();
    config.prio = CONFIG_PXA_RUNTIME_TASK_PRIORITY;
    config.inherit_cfg = false;
    config.thread_name = "pxa_runtime";
    config.pin_to_core = CONFIG_PXA_RUNTIME_TASK_AFFINITY;
    /* The stack must stay in internal RAM: the runtime reaches flash (NVS,
     * storage) and IDF asserts when a flash operation runs on a stack that
     * caches-disabled code cannot reach. A board whose bring-up leaves no
     * contiguous internal block of this size therefore has to free internal
     * RAM (see the SE column in the SenseCAP Watcher board notes) rather than
     * fall back to PSRAM. */
    config.stack_alloc_caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;

    config_status = esp_pthread_set_cfg(&config);
    if (config_status == ESP_OK) {
        create_status = pthread_create(&g_host.thread, NULL, thread_main, NULL);
    }
    (void)esp_pthread_set_cfg(&previous);
    if (config_status != ESP_OK || create_status != 0) {
        /* The caller retries; it reports the error once the attempts run out. */
        ESP_LOGW(PXA_ESP_HOST_TAG,
                 "Runtime thread creation failed: config=0x%x pthread=%d",
                 (unsigned)config_status, create_status);
        return 0;
    }
    (void)pthread_detach(g_host.thread);
    return 1;
}

static int start_runtime_services(void) {
    if (!g_host.initialized || g_host.queue == NULL) return 0;
    portENTER_CRITICAL(&g_process_state_lock);
    if (g_host.runtime_started) {
        portEXIT_CRITICAL(&g_process_state_lock);
        return 1;
    }
    if (g_host.runtime_starting) {
        portEXIT_CRITICAL(&g_process_state_lock);
        return 0;
    }
    g_host.runtime_starting = 1;
    portEXIT_CRITICAL(&g_process_state_lock);

    if (!start_runtime_thread()) {
        portENTER_CRITICAL(&g_process_state_lock);
        g_host.runtime_starting = 0;
        portEXIT_CRITICAL(&g_process_state_lock);
        return 0;
    }
    portENTER_CRITICAL(&g_process_state_lock);
    g_host.runtime_started = 1;
    g_host.runtime_starting = 0;
    portEXIT_CRITICAL(&g_process_state_lock);
    ESP_LOGI(PXA_ESP_HOST_TAG,
             "Runtime started (internal stack=%u bytes)",
             (unsigned)runtime_task_stack_size());
    return 1;
}

static esp_timer_handle_t s_runtime_retry_timer = NULL;
static uint32_t s_runtime_retry_left = 0;

static void runtime_retry_cb(void* arg) {
    (void)arg;
    if (s_runtime_retry_left == 0) return;
    --s_runtime_retry_left;
    if (start_runtime_services()) {
        s_runtime_retry_left = 0;
        return;
    }
    if (s_runtime_retry_left == 0) {
        ESP_LOGE(PXA_ESP_HOST_TAG,
                 "Runtime stack never fit internal RAM; runtime unavailable");
        pxa_host_catalog_bootstrapped(false);
        return;
    }
    if (s_runtime_retry_left % 5 == 0) {
        ESP_LOGW(PXA_ESP_HOST_TAG,
                 "Runtime stack still does not fit internal RAM (%u retries left)",
                 (unsigned)s_runtime_retry_left);
    }
    (void)esp_timer_start_once(
        s_runtime_retry_timer,
        (uint64_t)PXA_ESP_HOST_RUNTIME_RETRY_MS * UINT64_C(1000));
}

static void schedule_runtime_retry(void) {
    if (s_runtime_retry_timer == NULL) {
        const esp_timer_create_args_t args = {
            .callback = runtime_retry_cb,
            .arg = NULL,
            .dispatch_method = ESP_TIMER_TASK,
            .name = "pxa_rt_stack",
        };
        if (esp_timer_create(&args, &s_runtime_retry_timer) != ESP_OK) {
            ESP_LOGE(PXA_ESP_HOST_TAG,
                     "Cannot create the runtime stack retry timer");
            return;
        }
    }
    if (s_runtime_retry_left == 0) {
        s_runtime_retry_left = PXA_ESP_HOST_RUNTIME_RETRY_ATTEMPTS;
    }
    ESP_LOGW(PXA_ESP_HOST_TAG,
             "Runtime stack did not fit internal RAM; retrying every %d ms",
             (int)PXA_ESP_HOST_RUNTIME_RETRY_MS);
    (void)esp_timer_start_once(
        s_runtime_retry_timer,
        (uint64_t)PXA_ESP_HOST_RUNTIME_RETRY_MS * UINT64_C(1000));
}

/* A failed start is retried in the background, a bounded number of times. */
static int start_runtime_services_or_retry(void) {
    if (start_runtime_services()) return 1;
    if (g_host.initialized && g_host.queue != NULL) schedule_runtime_retry();
    return 0;
}

/* --- engine prepare_start: bind host-owned UI services ------------------- */

static pxa_status_t set_ui_startup_config(
    uint64_t instance_id, pxa_component_t component) {
    uint8_t config[PXA_WAMR_ENGINE_MAX_CONFIG_BYTES];
    uint8_t payload[8];
    uint8_t environment_bytes[PXA_UI_ENVIRONMENT_WIRE_BYTES];
    uint8_t system_environment[2u * PXA_RECORD_HEADER_SIZE + PXA_SYSTEM_LOCALE_MAX_BYTES + 1u];
    _Static_assert(3u * PXA_RECORD_HEADER_SIZE + sizeof(payload) +
                   sizeof(environment_bytes) + sizeof(system_environment) <= sizeof(config),
                   "The complete startup environment must fit the WAMR config");
    char locale[PXA_SYSTEM_LOCALE_MAX_BYTES + 1u];
    uint8_t locale_size;
    uint8_t text_direction;
    size_t environment_size;
    pxa_ui_environment_t environment;
    pxa_writer_t writer;
    pxa_writer_t system_writer;
    pxa_status_t status = pxa_ui_get_environment(
        g_host.activation.services.ui, component, PXA_UI_PRIMARY_SURFACE, &environment);
    if (status != PXA_STATUS_OK) return status;
    read_display_environment(&environment, component);
    status = pxa_ui_encode_environment(
        &environment, environment_bytes, sizeof(environment_bytes),
        &environment_size);
    if (status != PXA_STATUS_OK) return status;
    pxa_writer_init(&writer, config, sizeof(config));
    pxa_write_u16(payload, PXA_UI_SERVICE_ID);
    pxa_write_u16(payload + 2, PXA_UI_SERVICE_MAJOR);
    pxa_write_u16(payload + 4, PXA_UI_SERVICE_MINOR);
    pxa_write_u16(payload + 6, 0);
    if (pxa_writer_record(&writer, PXA_CONFIG_SERVICE_VERSION, payload, 8) !=
        PXA_STATUS_OK) return writer.status;
    if (pxa_writer_record(&writer, PXA_UI_CONFIG_ENVIRONMENT,
                          environment_bytes, environment_size) !=
        PXA_STATUS_OK) return writer.status;
    portENTER_CRITICAL(&g_process_state_lock);
    locale_size = g_host.locale_size;
    text_direction = g_host.text_direction;
    memcpy(locale, g_host.locale, (size_t)locale_size + 1u);
    portEXIT_CRITICAL(&g_process_state_lock);
    pxa_writer_init(&system_writer, system_environment,
                    sizeof(system_environment));
    if (pxa_writer_record(&system_writer, PXA_SYSTEM_CONFIGURATION_LOCALE,
                          locale, locale_size) != PXA_STATUS_OK ||
        pxa_writer_record(&system_writer,
                          PXA_SYSTEM_CONFIGURATION_TEXT_DIRECTION,
                          &text_direction, 1u) != PXA_STATUS_OK ||
        pxa_writer_record(&writer, PXA_SYSTEM_CONFIG_ENVIRONMENT,
                          system_writer.data, system_writer.size) !=
            PXA_STATUS_OK) {
        return writer.status != PXA_STATUS_OK ? writer.status
                                               : system_writer.status;
    }
    return pxa_wamr_engine_set_config(
        g_host.engine, instance_id,
        (pxa_bytes_t){writer.data, writer.size});
}

static pxa_status_t prepare_start(void *context, pxa_component_t component,
                                  uint64_t instance_id, uint8_t kind) {
    pxa_window_backend_t backend;
    pxa_status_t status;
    (void)context;
    status = pxa_esp_ime_prepare(component,instance_id);
    if (status != PXA_STATUS_NOT_FOUND) {
        if (status) ESP_LOGE(PXA_ESP_HOST_TAG, "Prepare IME status=%ld", (long)status);
        return status;
    }
    if (kind != 1) return PXA_STATUS_OK;
    memset(&backend, 0, sizeof(backend));
    backend.struct_size = sizeof(backend);
    backend.apply = host_window_apply;
    backend.show_toast = host_window_toast;
    status = pxa_window_bind(g_host.activation.services.window, component, &backend);
    if (status != PXA_STATUS_OK) {
        ESP_LOGE(PXA_ESP_HOST_TAG, "Prepare window bind status=%ld", (long)status);
        return status;
    }
    /* on_start may request the extended snapshot immediately. Seed the
     * current display before entering Guest code, just like desktop/browser. */
    update_window_snapshot(component, NULL);
    status = pxa_ui_bind(g_host.activation.services.ui, component, &g_host.ui_backend);
    if (status != PXA_STATUS_OK) {
        ESP_LOGE(PXA_ESP_HOST_TAG, "Prepare UI bind status=%ld", (long)status);
        (void)pxa_window_unbind(g_host.activation.services.window, component);
        return status;
    }
    {
        pxa_ui_environment_t environment;
        status = pxa_ui_get_environment(g_host.activation.services.ui, component,
                                        PXA_UI_PRIMARY_SURFACE, &environment);
        if (status == PXA_STATUS_OK) {
            read_display_environment(&environment, component);
            pxa_esp_ime_environment(&environment,&g_host.ui_theme);
            /* The component is STARTING: no event can be posted yet. Its UI
             * service was seeded above, and onStart receives the snapshot. */
            if (g_host.ui_backend.environment_changed != NULL)
                status = g_host.ui_backend.environment_changed(
                    g_host.ui_backend.context, &environment);
        }
        if (status != PXA_STATUS_OK) {
            ESP_LOGE(PXA_ESP_HOST_TAG, "Prepare UI environment status=%ld", (long)status);
            (void)pxa_ui_unbind(g_host.activation.services.ui, component);
            (void)pxa_window_unbind(g_host.activation.services.window, component);
            return status;
        }
    }
    status = set_ui_startup_config(instance_id, component);
    if (status != PXA_STATUS_OK) {
        ESP_LOGE(PXA_ESP_HOST_TAG, "Prepare UI startup config status=%ld", (long)status);
        (void)pxa_ui_unbind(g_host.activation.services.ui, component);
        (void)pxa_window_unbind(g_host.activation.services.window, component);
        return status;
    }
    g_host.activation.ui_component = component;
    return PXA_STATUS_OK;
}

/* --- public interface ----------------------------------------------------- */

/* Roll back only the process resources created before the runtime thread starts. */
static void rollback_host_initialization(void) {
    if (g_host.watchdog_timer != NULL) {
        (void)esp_timer_delete(g_host.watchdog_timer);
        g_host.watchdog_timer = NULL;
    }
    if (g_host.maintenance_timer != NULL) {
        (void)esp_timer_delete(g_host.maintenance_timer);
        g_host.maintenance_timer = NULL;
    }
    if (g_host.clock_timer != NULL) {
        (void)esp_timer_delete(g_host.clock_timer);
        g_host.clock_timer = NULL;
    }
    pxa_esp_audio_deinitialize();
    if (g_host.queue != NULL) {
        vQueueDeleteWithCaps(g_host.queue);
        g_host.queue = NULL;
    }
    pxa_esp_ui_assets_clear();
    if (g_host.ui_adapter != NULL) {
        pxa_lvgl_ui_deinit(g_host.ui_adapter);
        g_host.ui_adapter = NULL;
    }
    release_ui_fonts();
    if (g_host.engine != NULL) {
        pxa_wamr_engine_set_runtime(g_host.engine, NULL);
        pxa_wamr_engine_deinit(g_host.engine);
        g_host.engine = NULL;
    }
    if (g_host.activation.runtime != NULL) {
        pxa_runtime_deinit(g_host.activation.runtime);
        g_host.activation.runtime = NULL;
    }
    activation_memory_release_all();
    free(g_host.ui_adapter_workspace);
    free(g_host.engine_workspace);
    free(g_host.runtime_workspace);
    memset(&g_host, 0, sizeof(g_host));
}

bool pxa_esp_host_initialize(void *ui_parent) {
    pxa_lvgl_ui_config_t ui_config;
    size_t workspace_size;
    esp_timer_create_args_t timer_args;
    const char *failed_stage = NULL;
    if (g_host.initialized) return true;
    g_host.display_interactive = 1;
    g_host.lifecycle_delivered = 2;
    memcpy(g_host.locale, "en-US", sizeof("en-US"));
    g_host.locale_size = (uint8_t)(sizeof("en-US") - 1u);
    g_host.text_direction = 0;
    g_host.activation.activating_job_slot = -1;
    g_host.work_epoch = ((uint64_t)esp_random() << 32) | esp_random();
    if (g_host.work_epoch == 0) g_host.work_epoch = 1;
    if (!pxa_host_activation_arena_init(
            &g_host.activation.activation_memory, NULL,
            esp_activation_alloc,
            esp_activation_free)) {
        ESP_LOGE(PXA_ESP_HOST_TAG,
                 "Activation arena initialization failed");
        return false;
    }
    if (!pxa_esp_package_store_initialize()) {
        ESP_LOGE(PXA_ESP_HOST_TAG, "Package store initialization failed");
        return false;
    }
#if defined(CONFIG_LV_USE_FREETYPE) && CONFIG_LV_USE_FREETYPE
    (void)pxa_esp_font_source_acquire(pxa_esp_system_font_path(),&g_host.ui_font_source);
#endif
    pxa_esp_ime_initialize(allocate_instance_id,post_command,wake_runtime_thread);
    pxa_esp_store_cache_cleanup();

    /* Retained LVGL UI backend. */
    memset(&ui_config, 0, sizeof(ui_config));
    ui_config.struct_size = sizeof(ui_config);
    ui_config.parent_object = ui_parent;
    ui_config.allocator_context = NULL;
    ui_config.allocate = esp_ui_alloc;
    ui_config.release = esp_ui_free;
    ui_config.execute = esp_lvgl_execute;
    ui_config.execute_canvas = esp_lvgl_execute_canvas;
    ui_config.execute_font_glyph = esp_lvgl_execute_locked;
#ifdef PXA_NATIVE_ALPHA_CANVAS_REFRESH
    ui_config.alpha_canvas_compositor_refresh = true;
#endif
    ui_config.primary_environment.surface = PXA_UI_PRIMARY_SURFACE;
    ui_config.primary_environment.density_q16 = UINT32_C(1) << 16;
    ui_config.primary_environment.font_scale_q16 = UINT32_C(1) << 16;
    read_display_environment(&ui_config.primary_environment, PXA_COMPONENT_INVALID);
    pxa_lvgl_ui_theme_init(&ui_config.theme);
    g_host.ui_caption_font = load_ui_font(12, pxa_esp_ui_shell_text_font());
    g_host.ui_label_font = load_ui_font(14, pxa_esp_ui_shell_text_font());
    g_host.ui_body_font = load_ui_font(16, pxa_esp_ui_shell_text_font());
    g_host.ui_title_font = load_ui_font(20, pxa_esp_ui_shell_title_font());
    g_host.ui_headline_font = load_ui_font(24, pxa_esp_ui_shell_title_font());
    g_host.ui_display_font = load_ui_font(28, pxa_esp_ui_shell_title_font());
    ui_config.theme.caption_font = g_host.ui_caption_font != NULL
                                       ? g_host.ui_caption_font
                                       : pxa_esp_ui_shell_text_font();
    ui_config.theme.label_font = g_host.ui_label_font != NULL
                                     ? g_host.ui_label_font
                                     : ui_config.theme.caption_font;
    ui_config.theme.body_font = g_host.ui_body_font != NULL
                                    ? g_host.ui_body_font
                                    : pxa_esp_ui_shell_text_font();
    ui_config.theme.title_font = g_host.ui_title_font != NULL
                                     ? g_host.ui_title_font
                                     : pxa_esp_ui_shell_title_font();
    ui_config.theme.headline_font = g_host.ui_headline_font != NULL
                                        ? g_host.ui_headline_font
                                        : ui_config.theme.title_font;
    ui_config.theme.display_font = g_host.ui_display_font != NULL
                                       ? g_host.ui_display_font
                                       : ui_config.theme.title_font;
    ui_config.theme.icon_font = pxa_lvgl_ui_icon_font(
        ui_config.primary_environment.density_q16);
    g_host.ui_theme = ui_config.theme;
    g_host.ui_theme_generation = 1u;
    ui_config.resolve_asset = pxa_esp_ui_asset_resolve;
    ui_config.acquire_image = acquire_ui_image;
    ui_config.release_asset = pxa_esp_ui_asset_release;
#if defined(CONFIG_LV_USE_FREETYPE) && CONFIG_LV_USE_FREETYPE
    ui_config.sized_text_font_path = pxa_esp_host_ui_font_path();
#endif
    ui_config.event_callback = on_ui_event;
    ui_config.text_input_focus = pxa_esp_ime_editor_focus;
    ui_config.now_us = host_now_us;
    pxa_esp_ime_environment(&ui_config.primary_environment,&g_host.ui_theme);
    ui_config.primary_environment.color_scheme = g_host.color_scheme;
    ui_config.primary_environment.features =
        PXA_UI_FEATURE_CANVAS | PXA_UI_FEATURE_VIRTUAL_LIST |
        PXA_UI_FEATURE_GRID | PXA_UI_FEATURE_RGB565_BITMAP |
        PXA_UI_FEATURE_CONTROLLER_INPUT | PXA_UI_FEATURE_CONTROLLER_AXES | PXA_UI_FEATURE_TEXT_INPUT_CONTROL |
        PXA_UI_FEATURE_DYNAMIC_TEXT | PXA_UI_FEATURE_PASSWORD_INPUT |
        PXA_UI_FEATURE_FONT_GLYPH | PXA_UI_FEATURE_IMAGE_SAMPLING;
#if defined(CONFIG_LV_USE_FREETYPE) && CONFIG_LV_USE_FREETYPE
    ui_config.primary_environment.features |= PXA_UI_FEATURE_SIZED_TEXT;
#endif
    workspace_size = pxa_lvgl_ui_workspace_size();
    if (workspace_size == 0) {
        failed_stage = "size-lvgl-workspace";
        goto failed;
    }
    g_host.ui_adapter_workspace = esp_alloc(workspace_size);
    if (g_host.ui_adapter_workspace == NULL) {
        failed_stage = "allocate-lvgl-workspace";
        goto failed;
    }
    if (pxa_lvgl_ui_init(g_host.ui_adapter_workspace, workspace_size,
                            &ui_config, &g_host.ui_adapter,
                            &g_host.ui_backend) != PXA_STATUS_OK) {
        failed_stage = "initialize-lvgl-adapter";
        goto failed;
    }
    pxa_esp_surface_set_ui_alpha_provider(provide_ui_alpha_plane, &g_host);
    pxa_esp_surface_set_release_ready_callback(on_surface_release_ready, NULL);
    /* Command queue. */
    g_host.queue = xQueueCreateWithCaps(
        CONFIG_PXA_COMMAND_QUEUE_LENGTH, sizeof(pxa_esp_host_command_t),
        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (g_host.queue == NULL) {
        ESP_LOGW(PXA_ESP_HOST_TAG,
                 "PSRAM command queue allocation failed; using internal SRAM");
        g_host.queue = xQueueCreateWithCaps(
            CONFIG_PXA_COMMAND_QUEUE_LENGTH, sizeof(pxa_esp_host_command_t),
            MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    if (g_host.queue == NULL) {
        failed_stage = "allocate-command-queue";
        goto failed;
    }
    ESP_LOGI(PXA_ESP_HOST_TAG,
             "Command queue ready in %s (%u x %u bytes); pointer mailbox %u x %u bytes",
             esp_ptr_external_ram(g_host.queue) ? "PSRAM" : "internal SRAM",
             (unsigned)CONFIG_PXA_COMMAND_QUEUE_LENGTH,
             (unsigned)sizeof(pxa_esp_host_command_t),
             (unsigned)PXA_HOST_POINTER_MAILBOX_CAPACITY,
             (unsigned)sizeof(g_host.pointer_mailbox));
    /* Guest timers stay disarmed until an app or native IME uses the engine. */
    memset(&timer_args, 0, sizeof(timer_args));
    timer_args.callback = on_maintenance_timer;
    timer_args.arg = NULL;
    timer_args.name = "pxa-maintenance";
    timer_args.skip_unhandled_events = true;
    if (esp_timer_create(&timer_args, &g_host.maintenance_timer) != ESP_OK) {
        failed_stage = "create-maintenance-timer";
        goto failed;
    }
    timer_args.callback = on_clock_timer;
    timer_args.name = "pxa_clock";
    timer_args.skip_unhandled_events = true;
    if (esp_timer_create(&timer_args, &g_host.clock_timer) != ESP_OK) {
        failed_stage = "create-clock-timer";
        goto failed;
    }
    memset(&timer_args, 0, sizeof(timer_args));
    timer_args.callback = on_watchdog_timer;
    timer_args.name = "pxa_call";
    timer_args.skip_unhandled_events = true;
    if (esp_timer_create(&timer_args, &g_host.watchdog_timer) != ESP_OK) {
        failed_stage = "create-watchdog-timer";
        goto failed;
    }
    pxa_esp_ui_shell_bind();
    g_host.initialized = 1;
    ESP_LOGI(PXA_ESP_HOST_TAG,
             "Host initialized; package discovery waits for runtime start (stack=%u bytes)",
             (unsigned)runtime_task_stack_size());
    return true;

failed:
    ESP_LOGE(PXA_ESP_HOST_TAG, "Host initialization failed at %s",
             failed_stage == NULL ? "unknown" : failed_stage);
    rollback_host_initialization();
    return false;
}

bool pxa_esp_host_start_runtime(void) {
    return start_runtime_services_or_retry() != 0;
}

void pxa_esp_host_guest_timers(bool *maintenance, bool *watchdog) {
    *maintenance = esp_timer_is_active(g_host.maintenance_timer);
    *watchdog = esp_timer_is_active(g_host.watchdog_timer);
}

pxa_status_t pxa_host_submit_install(const char *source, pxa_host_completion_fn completion,
                                     void *context) {
    if (!source || !*source || strlen(source) >= sizeof(((pxa_esp_file_install_t *)0)->source))
        return PXA_STATUS_INVALID_ARGUMENT;
    if (!g_host.initialized) return PXA_STATUS_UNAVAILABLE;
    pxa_esp_host_public_state_t state;
    public_state_snapshot(&state);
    if (state.package_active) return PXA_STATUS_BUSY;
    pxa_native_file_t *job = heap_caps_calloc(1, sizeof(*job), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!job) return PXA_STATUS_RESOURCE_LIMIT;
    job->completion = completion;
    job->context = context;
    strcpy(job->file.source, source);
    pxa_esp_host_command_t command = {.type = PXA_ESP_HOST_CMD_INSTALL_FILE};
    command.payload.install_file = job;
    if (post_command(&command)) return PXA_STATUS_OK;
    native_file_dispose(job);
    return PXA_STATUS_BUSY;
}

bool pxa_esp_host_request_install_package_file(const char *source) {
    return pxa_host_submit_install(source, NULL, NULL) == PXA_STATUS_OK;
}

bool pxa_esp_host_request_move_package(const char *identity) {
    if(!g_host.initialized || !identity || !identity[0] || strlen(identity)>=PXA_HOST_COMMAND_MAX_IDENTITY_BYTES)return false;
    pxa_esp_host_public_state_t state;public_state_snapshot(&state);
    if(state.package_active)return false;
    pxa_esp_host_command_t command={.type=PXA_ESP_HOST_CMD_MOVE_PACKAGE};
    snprintf(command.payload.identity.identity,sizeof(command.payload.identity.identity),"%s",identity);
    return post_command(&command)!=0;
}
bool pxa_esp_host_request_move_resources(const char *identity) {
    if(!g_host.initialized || !identity || !identity[0] || strlen(identity)>=PXA_HOST_COMMAND_MAX_IDENTITY_BYTES)return false;
    pxa_esp_host_public_state_t state;public_state_snapshot(&state);
    if(state.package_active)return false;
    pxa_esp_host_command_t command={.type=PXA_ESP_HOST_CMD_MOVE_RESOURCES};
    snprintf(command.payload.identity.identity,sizeof(command.payload.identity.identity),"%s",identity);
    return post_command(&command)!=0;
}

void pxa_esp_host_sync_builtins(void) {
    pxa_esp_package_store_sync_builtins();
}

bool pxa_esp_host_refresh_inbox(void) {
    return g_host.initialized && pxa_esp_package_store_refresh_inbox();
}

bool pxa_esp_host_stage_package_file(const char *source_path) {
    return g_host.initialized &&
           pxa_esp_package_store_stage_file(source_path);
}

bool pxa_esp_host_install_package_file(const char *source_path) {
    return g_host.initialized &&
           pxa_esp_package_store_install_file(source_path);
}

bool pxa_esp_host_launch(const char *identity) {
    pxa_esp_host_command_t command;
    if (!g_host.initialized || identity == NULL) return false;
    if (!start_runtime_services_or_retry()) {
        ESP_LOGE(PXA_ESP_HOST_TAG,
                 "Unable to start runtime for Package %s", identity);
        launch_notice("应用运行环境启动失败", "Unable to start the app runtime");
        return false;
    }
    memset(&command, 0, sizeof(command));
    command.type = (uint8_t)PXA_ESP_HOST_CMD_START;
    snprintf(command.payload.identity.identity,
             sizeof(command.payload.identity.identity), "%s", identity);
    ESP_LOGI(PXA_ESP_HOST_TAG, "Queueing launch request: %s", identity);
    pxa_esp_ui_shell_post_app_launch(command.payload.identity.identity);
    if (!post_command(&command)) {
        ESP_LOGW(PXA_ESP_HOST_TAG,
                 "Launch queue full; request rejected: %s", identity);
        pxa_esp_ui_shell_dismiss_app_launch(command.payload.identity.identity);
        launch_notice("启动队列已满，请稍后重试", "Launch queue full. Try again shortly.");
        return false;
    }
    return true;
}

bool pxa_esp_host_back(void) {
    pxa_esp_host_command_t command;
    pxa_esp_host_public_state_t public_state;
    if (!g_host.initialized) return false;
    public_state_snapshot(&public_state);
    if (!public_state.main_active) return false;
    memset(&command, 0, sizeof(command));
    command.type = (uint8_t)PXA_ESP_HOST_CMD_BACK;
    command.payload.instance.instance_id = public_state.main_instance_id;
    return post_command(&command) != 0;
}

bool pxa_esp_host_stop(const char *identity) {
    return pxa_esp_host_stop_with_reason(identity, 0, PXA_STOP_NORMAL);
}

static pxa_status_t queue_stop(const char *identity, uint64_t host_instance_id,
                               uint8_t reason, TickType_t wait) {
    pxa_esp_host_command_t command;
    pxa_esp_host_public_state_t state;
    if (!g_host.initialized || !g_host.queue) return PXA_STATUS_UNAVAILABLE;
    if (!identity || !*identity || reason > PXA_STOP_SHUTDOWN)
        return PXA_STATUS_INVALID_ARGUMENT;
    public_state_snapshot(&state);
    if (!state.package_active || !state.main_instance_id ||
        (host_instance_id && state.main_instance_id != host_instance_id) ||
        strcmp(state.identity, identity) != 0)
        return PXA_STATUS_NOT_FOUND;
    memset(&command, 0, sizeof(command));
    command.type = (uint8_t)PXA_ESP_HOST_CMD_STOP;
    // Pin the original instance before waiting. Never retarget a relaunch.
    command.payload.stop.host_instance_id = state.main_instance_id;
    command.payload.stop.reason = reason;
    if (xQueueSendToBack(g_host.queue, &command, wait) != pdTRUE)
        return PXA_STATUS_BUSY;
    wake_runtime_thread();
    return PXA_STATUS_OK;
}

pxa_status_t pxa_esp_host_management_stop(const char *identity) {
    return queue_stop(identity, 0, PXA_STOP_NORMAL, pdMS_TO_TICKS(250));
}

bool pxa_esp_host_stop_with_reason(const char *identity,
                                    uint64_t host_instance_id,
                                    uint8_t reason) {
    return queue_stop(identity, host_instance_id, reason, 0) == PXA_STATUS_OK;
}

bool pxa_esp_host_is_instance_active(const char *identity,
                                      uint64_t host_instance_id) {
    pxa_esp_host_public_state_t state;
    if (!g_host.initialized || identity == NULL || host_instance_id == 0)
        return false;
    public_state_snapshot(&state);
    return state.package_active &&
           state.main_instance_id == host_instance_id &&
           strcmp(state.identity, identity) == 0;
}

bool pxa_esp_host_set_app_foreground(const char *identity,
                                      uint64_t host_instance_id,
                                      bool foreground) {
    pxa_esp_host_public_state_t state;
    if (!g_host.initialized || identity == NULL) return false;
    public_state_snapshot(&state);
    if (!state.main_active || host_instance_id == 0 ||
        state.main_instance_id != host_instance_id ||
        strcmp(state.identity, identity) != 0)
        return false;
    portENTER_CRITICAL(&g_process_state_lock);
    g_host.ui_foreground_requested = foreground ? 1u : 0u;
    portEXIT_CRITICAL(&g_process_state_lock);
    wake_runtime_thread();
    return true;
}

void pxa_esp_ui_set_canvas_covered_top(int32_t height) {
    pxa_lvgl_ui_set_canvas_covered_top(g_host.ui_adapter, height);
    __atomic_store_n(&g_canvas_covered_top, height, __ATOMIC_RELEASE);
}

bool pxa_esp_host_set_display_interactive(bool interactive) {
    if (!g_host.initialized) return false;
    portENTER_CRITICAL(&g_process_state_lock);
    g_host.display_interactive = interactive ? 1u : 0u;
    portEXIT_CRITICAL(&g_process_state_lock);
    wake_runtime_thread();
    return true;
}

bool pxa_esp_host_prepare_shutdown(uint32_t timeout_ms) {
    pxa_esp_host_command_t command;
    pxa_esp_host_public_state_t state;
    uint64_t deadline_us;
    if (!g_host.initialized || timeout_ms == 0 || timeout_ms > 5000 ||
        xTaskGetCurrentTaskHandle() == g_host.runtime_task)
        return false;
    public_state_snapshot(&state);
    if (!state.package_active) return true;
    portENTER_CRITICAL(&g_process_state_lock);
    g_host.shutdown_complete = 0;
    portEXIT_CRITICAL(&g_process_state_lock);
    memset(&command, 0, sizeof(command));
    command.type = (uint8_t)PXA_ESP_HOST_CMD_SHUTDOWN;
    command.payload.shutdown.timeout_ms = timeout_ms;
    if (!post_command(&command)) return false;
    deadline_us = host_now_us(NULL) +
                  (uint64_t)(timeout_ms + 500u) * UINT64_C(1000);
    do {
        uint8_t complete;
        portENTER_CRITICAL(&g_process_state_lock);
        complete = g_host.shutdown_complete;
        portEXIT_CRITICAL(&g_process_state_lock);
        if (complete) return true;
        vTaskDelay(pdMS_TO_TICKS(20));
    } while (host_now_us(NULL) < deadline_us);
    return false;
}

bool pxa_esp_host_is_active(const char *identity) {
    pxa_esp_host_public_state_t public_state;
    if (!g_host.initialized || identity == NULL) return false;
    public_state_snapshot(&public_state);
    return public_state.package_active &&
           strcmp(public_state.identity, identity) == 0;
}

bool pxa_esp_host_captures_volume_keys(void) {
    pxa_esp_host_public_state_t public_state;
    if (!g_host.initialized) return false;
    public_state_snapshot(&public_state);
    return public_state.main_active &&
           public_state.volume_key_capture_active != 0;
}

bool pxa_esp_host_post_key(uint16_t key) {
    pxa_esp_host_command_t command;
    if (!g_host.initialized) return false;
    const uint64_t instance_id = active_input_instance_id();
    if (instance_id == 0) {
        return false;
    }
    memset(&command, 0, sizeof(command));
    command.type = (uint8_t)PXA_ESP_HOST_CMD_UI_EVENT;
    command.payload.ui_event.surface = PXA_UI_PRIMARY_SURFACE;
    command.payload.ui_event.node = 1u;
    command.payload.ui_event.value = (int32_t)key;
    command.payload.ui_event.kind = PXA_UI_EVENT_KEY;
    command.payload.ui_event.flags = PXA_UI_EVENT_FLAG_RELIABLE;
    command.payload.ui_event.instance_id = instance_id;
    command.payload.ui_event.timestamp_us = host_now_us(NULL);
    return post_command(&command) != 0;
}

bool pxa_esp_host_accepts_controller_input(void) {
    if (!g_host.initialized) return false;
    /* Called by the board input poll: read flags only, never copy identities
     * or traverse a UI registry owned by the runtime task. */
    portENTER_CRITICAL(&g_public_state_lock);
    const uint8_t accepts = g_host.public_state.main_active &&
        g_host.public_state.controller_input_active;
    portEXIT_CRITICAL(&g_public_state_lock);
    portENTER_CRITICAL(&g_process_state_lock);
    const uint8_t foreground = g_host.ui_foreground_requested;
    portEXIT_CRITICAL(&g_process_state_lock);
    return foreground && accepts;
}

bool pxa_esp_host_post_controller_state(uint8_t controller, bool connected,
                                        uint32_t buttons) {
    return pxa_esp_host_post_gamepad(controller, connected, buttons, 0, 0, NULL);
}

bool pxa_esp_host_post_gamepad(uint8_t controller, bool connected, uint32_t buttons,
                              uint32_t stick_buttons, uint8_t sticks, const int16_t axes[4]) {
    pxa_esp_host_command_t command;
    if (!g_host.initialized || (!connected && buttons != 0) ||
        (buttons & ~PXA_UI_CONTROLLER_BUTTON_MASK) != 0)
        return false;
    const uint64_t instance_id = active_input_instance_id();
    if (instance_id == 0)
        return false;
    memset(&command, 0, sizeof(command));
    command.type = (uint8_t)PXA_ESP_HOST_CMD_CONTROLLER;
    command.payload.controller.instance_id = instance_id;
    command.payload.controller.timestamp_us = host_now_us(NULL);
    command.payload.controller.controller = controller;
    command.payload.controller.connected = connected ? 1u : 0u;
    command.payload.controller.buttons = buttons;
    command.payload.controller.stick_buttons = stick_buttons;
    command.payload.controller.sticks = sticks;
    if (sticks) memcpy(command.payload.controller.axes, axes, sizeof(command.payload.controller.axes));
    return post_command(&command) != 0;
}

bool pxa_esp_host_active_identity(char *identity, size_t capacity) {
    pxa_esp_host_public_state_t public_state;
    size_t identity_size;
    if (!g_host.initialized || identity == NULL || capacity == 0) return false;
    public_state_snapshot(&public_state);
    if (!public_state.package_active || !public_state.main_active) {
        identity[0] = '\0';
        return false;
    }
    identity_size = strlen(public_state.identity);
    if (identity_size >= capacity) {
        identity[0] = '\0';
        return false;
    }
    memcpy(identity, public_state.identity, identity_size + 1u);
    return true;
}

void pxa_esp_host_set_runtime_event_callback(
    pxa_host_runtime_event_fn callback, void *context) {
    portENTER_CRITICAL(&g_runtime_event_lock);
    g_runtime_event_callback = callback;
    g_runtime_event_context = context;
    portEXIT_CRITICAL(&g_runtime_event_lock);
}

void pxa_esp_host_set_system_request_callback(
    pxa_host_system_request_fn callback, void *context) {
    portENTER_CRITICAL(&g_system_request_lock);
    g_system_request_callback = callback;
    g_system_request_context = context;
    portEXIT_CRITICAL(&g_system_request_lock);
}

void pxa_esp_host_set_window_changed_callback(
    pxa_host_window_changed_fn callback, void *context) {
    portENTER_CRITICAL(&g_window_changed_lock);
    g_window_changed_callback = callback;
    g_window_changed_context = context;
    portEXIT_CRITICAL(&g_window_changed_lock);
}

bool pxa_esp_host_complete_system_request(const char *identity_key,
                                          uint32_t component,
                                          pxa_request_token_t request_token, int32_t status,
                                          const void *payload,
                                          size_t payload_size) {
    pxa_host_system_response_t *response;
    pxa_esp_host_command_t command;
    size_t identity_size;
    if (!g_host.initialized || identity_key == NULL || component == 0 ||
        request_token == 0 || (payload == NULL && payload_size != 0) ||
        payload_size > PXA_MAX_CONTROL_MESSAGE - 16u ||
        payload_size > SIZE_MAX - sizeof(*response)) {
        return false;
    }
    identity_size = strlen(identity_key);
    if (identity_size == 0 || identity_size >= sizeof(response->identity_key))
        return false;
    response = malloc(sizeof(*response) + payload_size);
    if (response == NULL) return false;
    memset(response, 0, sizeof(*response));
    memcpy(response->identity_key, identity_key, identity_size + 1u);
    response->component = (pxa_component_t)component;
    response->request_token = request_token;
    response->status = pxa_status_is_known((pxa_status_t)status)
                           ? (pxa_status_t)status
                           : PXA_STATUS_INTERNAL;
    response->payload_size = payload_size;
    if (payload_size != 0) memcpy(response->payload, payload, payload_size);
    memset(&command, 0, sizeof(command));
    command.type = (uint8_t)PXA_ESP_HOST_CMD_SYSTEM_COMPLETE;
    command.payload.system_complete.response = response;
    if (!post_command(&command)) {
        free(response);
        return false;
    }
    return true;
}

bool pxa_esp_host_post_system_event(const char *identity_key, uint32_t component,
                                    uint16_t opcode, pxa_request_token_t request_token,
                                    const void *payload,
                                    size_t payload_size) {
    pxa_host_system_event_t *event;
    pxa_esp_host_command_t command;
    size_t identity_size;
    if (!g_host.initialized || identity_key == NULL || component == 0 ||
        opcode < UINT16_C(0x8000) || (payload == NULL && payload_size != 0) ||
        payload_size > PXA_MAX_CONTROL_MESSAGE - 12u ||
        payload_size > SIZE_MAX - sizeof(*event)) {
        return false;
    }
    identity_size = strlen(identity_key);
    if (identity_size == 0 || identity_size >= sizeof(event->identity_key))
        return false;
    event = malloc(sizeof(*event) + payload_size);
    if (event == NULL) return false;
    memset(event, 0, sizeof(*event));
    memcpy(event->identity_key, identity_key, identity_size + 1u);
    event->component = (pxa_component_t)component;
    event->request_token = request_token;
    event->opcode = opcode;
    event->payload_size = payload_size;
    if (payload_size != 0) memcpy(event->payload, payload, payload_size);
    memset(&command, 0, sizeof(command));
    command.type = (uint8_t)PXA_ESP_HOST_CMD_SYSTEM_EVENT;
    command.payload.system_event.event = event;
    if (!post_command(&command)) {
        free(event);
        return false;
    }
    return true;
}

bool pxa_esp_host_post_app_system_event(const char *identity_key,
                                        uint16_t opcode, const void *payload,
                                        size_t payload_size) {
    pxa_host_system_event_t *event;
    pxa_esp_host_command_t command;
    size_t identity_size;
    if (!g_host.initialized || identity_key == NULL ||
        opcode < UINT16_C(0x8000) ||
        (payload == NULL && payload_size != 0) ||
        payload_size > PXA_MAX_CONTROL_MESSAGE - 12u ||
        payload_size > SIZE_MAX - sizeof(*event)) {
        return false;
    }
    identity_size = strlen(identity_key);
    if (identity_size == 0 || identity_size >= sizeof(event->identity_key))
        return false;
    event = malloc(sizeof(*event) + payload_size);
    if (event == NULL) return false;
    memset(event, 0, sizeof(*event));
    memcpy(event->identity_key, identity_key, identity_size + 1u);
    event->component = PXA_COMPONENT_INVALID;
    event->opcode = opcode;
    event->payload_size = payload_size;
    if (payload_size != 0) memcpy(event->payload, payload, payload_size);
    memset(&command, 0, sizeof(command));
    command.type = (uint8_t)PXA_ESP_HOST_CMD_SYSTEM_EVENT;
    command.payload.system_event.event = event;
    if (!post_command(&command)) {
        free(event);
        return false;
    }
    return true;
}

bool pxa_esp_host_set_color_scheme(pxa_host_color_scheme_t color_scheme) {
    if (!g_host.initialized || color_scheme > PXA_HOST_COLOR_SCHEME_DARK)
        return false;
    portENTER_CRITICAL(&g_process_state_lock);
    g_host.pending_color_scheme = (pxa_ui_color_scheme_t)color_scheme;
    g_host.color_scheme_pending = 1;
    portEXIT_CRITICAL(&g_process_state_lock);
    wake_runtime_thread();
    return true;
}

bool pxa_esp_host_set_ui_palette(const uint32_t rgba[10]) {
    if (!g_host.initialized || rgba == NULL) return false;
    uint32_t extended[PXA_UI_THEME_ROLE_COUNT];
    size_t index;
    memcpy(extended, rgba, 10u * sizeof(uint32_t));
    for (index = PXA_UI_THEME_COLOR_COUNT;
         index < PXA_UI_THEME_ROLE_COUNT; ++index)
        extended[index] = rgba[1];
    extended[16] = extended[18] = extended[20] = rgba[2];
    extended[22] = extended[24] = rgba[2];
    extended[17] = extended[19] = extended[23] = rgba[3];
    extended[21] = extended[25] = rgba[3];
    extended[15] = rgba[5];
    extended[26] = rgba[6];
    extended[27] = rgba[9];
    extended[28] = rgba[3];
    extended[30] = rgba[4];
    extended[31] = rgba[2];
    return pxa_esp_host_set_ui_palette_extended(extended);
}

bool pxa_esp_host_set_ui_palette_extended(
    const uint32_t rgba[PXA_UI_THEME_ROLE_COUNT]) {
    if (!g_host.initialized || rgba == NULL) return false;
    portENTER_CRITICAL(&g_process_state_lock);
    memcpy(g_host.pending_ui_palette, rgba, sizeof(g_host.pending_ui_palette));
    g_host.ui_palette_pending = 1;
    portEXIT_CRITICAL(&g_process_state_lock);
    wake_runtime_thread();
    return true;
}

bool pxa_esp_host_set_ui_metrics(uint16_t base_spacing_px, uint16_t base_radius_px) {
    if (!g_host.initialized || !base_spacing_px) return false;
    portENTER_CRITICAL(&g_process_state_lock);
    g_host.ui_spacing_px = base_spacing_px;
    g_host.ui_radius_px = base_radius_px;
    portEXIT_CRITICAL(&g_process_state_lock);
    return true;
}

void pxa_esp_host_ui_metrics(uint16_t *base_spacing_px, uint16_t *base_radius_px) {
    portENTER_CRITICAL(&g_process_state_lock);
    *base_spacing_px = g_host.ui_spacing_px;
    *base_radius_px = g_host.ui_radius_px;
    portEXIT_CRITICAL(&g_process_state_lock);
}

bool pxa_esp_host_set_locale(const char *locale, uint8_t text_direction) {
    size_t size;
    if (!g_host.initialized || locale == NULL || text_direction > 1u) {
        return false;
    }
    size = strlen(locale);
    if (size < 2u || size > PXA_SYSTEM_LOCALE_MAX_BYTES) return false;
    portENTER_CRITICAL(&g_process_state_lock);
    memcpy(g_host.locale, locale, size + 1u);
    g_host.locale_size = (uint8_t)size;
    g_host.text_direction = text_direction;
    portEXIT_CRITICAL(&g_process_state_lock);
    return true;
}

bool pxa_esp_host_locale_is_chinese(void) {
    bool chinese;
    portENTER_CRITICAL(&g_process_state_lock);
    chinese = g_host.locale[0] == 'z' && g_host.locale[1] == 'h';
    portEXIT_CRITICAL(&g_process_state_lock);
    return chinese;
}

bool pxa_esp_host_set_window_insets(const pxa_window_insets_t *safe_insets,
                                    const pxa_window_insets_t *system_bar_insets) {
    if (!g_host.initialized ||
        (safe_insets == NULL && system_bar_insets == NULL))
        return false;
    portENTER_CRITICAL(&g_process_state_lock);
    if (safe_insets != NULL) g_host.pending_safe_insets = *safe_insets;
    if (system_bar_insets != NULL)
        g_host.pending_system_bar_insets = *system_bar_insets;
    g_host.window_insets_pending = 1;
    portEXIT_CRITICAL(&g_process_state_lock);
    wake_runtime_thread();
    return true;
}

bool pxa_esp_host_set_display_geometry(uint32_t shape, const uint16_t radii[4]) {
    if (!g_host.initialized || radii == NULL ||
        shape > PXA_UI_DISPLAY_SHAPE_CUSTOM)
        return false;
    portENTER_CRITICAL(&g_process_state_lock);
    g_host.display_shape = shape;
    for (uint8_t index = 0; index < 4; ++index)
        g_host.corner_radii[index] = radii[index];
    g_host.window_insets_pending = 1;
    portEXIT_CRITICAL(&g_process_state_lock);
    wake_runtime_thread();
    return true;
}

typedef struct {
    pxa_host_package_info_t *packages;
    size_t capacity;
    size_t count;
    bool input_methods_only;
    const char *active_identity;
    pxa_host_package_visitor_fn visit;
    void *context;
} pxa_esp_host_package_projection_t;

static bool project_host_package(const pxa_esp_package_record_t *record,
                                 void *user_data) {
    pxa_esp_host_package_projection_t *projection = user_data;
    pxa_host_package_info_t *package;
    if (record == NULL || projection == NULL) {
        return false;
    }
    if (projection->input_methods_only && !record->input_method) return true;
    if (!projection->packages && !projection->visit) { ++projection->count; return true; }
    if (projection->count>=projection->capacity) return false;
    pxa_host_package_info_t item;
    package = projection->visit ? &item : &projection->packages[projection->count];
    ++projection->count;
    memset(package, 0, sizeof(*package));
    snprintf(package->id, sizeof(package->id), "%s", record->id);
    snprintf(package->app_id, sizeof(package->app_id), "%s", record->app_id);
    copy_utf8_c_string(package->name, sizeof(package->name), record->name);
    snprintf(package->version, sizeof(package->version), "%s",
             record->version);
    if (record->has_publisher_root) {
        memcpy(package->publisher_root, record->publisher_root,
               sizeof(package->publisher_root));
        package->has_publisher_root = true;
    }
    package->built_in = record->built_in;
    package->installed = record->installed;
    package->staged = record->staged;
    package->enabled = record->enabled;
    package->has_private_data = record->has_private_data;
    package->movable = record->movable;
    package->resources_movable = record->resources_movable;
    package->legacy_storage = record->legacy_storage;
    package->archived = record->archived;
    package->ambiguous = record->ambiguous;
    package->mount_epoch = record->mount_epoch;
    package->file_view_types = record->file_view_types;
    package->metadata_revision = record->metadata_revision;
    package->package_bytes = record->package_bytes;
    package->permission_count = record->permission_count;
    package->granted_permission_count = record->granted_permission_count;
    package->active = projection->active_identity && strcmp(projection->active_identity, record->id) == 0;
    if (projection->visit) projection->visit(projection->context, package);
    return projection->count < projection->capacity;
}

pxa_status_t pxa_host_try_visit_packages(pxa_host_package_visitor_fn visit,
                                         void *context, size_t *count) {
    if (count) *count = 0;
    pxa_status_t status = pxa_host_package_catalog_status();
    if (status != PXA_STATUS_OK) return status;
    if (!g_host.initialized) return PXA_STATUS_BAD_STATE;
    pxa_esp_host_package_projection_t projection = {
        .capacity = SIZE_MAX, .visit = visit, .context = context
    };
    pxa_esp_host_public_state_t state;
    if (visit) {
        public_state_snapshot(&state);
        if (state.package_active) projection.active_identity = state.identity;
    }
    return pxa_esp_package_store_try_visit(PXA_ESP_PACKAGE_VIEW_MANAGED,
        visit ? project_host_package : NULL, &projection, count);
}

size_t pxa_esp_host_package_count(void) {
    if (!g_host.initialized) return 0;
    return pxa_esp_package_store_count(PXA_ESP_PACKAGE_VIEW_MANAGED);
}

size_t pxa_esp_host_list_packages(pxa_host_package_info_t *packages,
                                  size_t capacity, bool input_methods_only,
                                  pxa_host_package_visitor_fn visit, void *context) {
    pxa_esp_host_public_state_t public_state;
    pxa_esp_host_package_projection_t projection;
    if (!g_host.initialized || ((packages || visit) && !capacity)) return 0;
    projection.packages = packages;
    projection.capacity = capacity;
    projection.count = 0;
    projection.input_methods_only = input_methods_only;
    projection.visit = visit;
    projection.context = context;
    projection.active_identity = NULL;
    if (packages || visit) {
        public_state_snapshot(&public_state);
        if (public_state.package_active) projection.active_identity = public_state.identity;
    }
    (void)pxa_esp_package_store_visit(PXA_ESP_PACKAGE_VIEW_MANAGED,
                                      project_host_package, &projection);
    return projection.count;
}

static bool copy_package_metadata_text(char *output, size_t capacity,
                                       pxa_bytes_t value) {
    if (output == NULL || capacity == 0 || value.size >= capacity ||
        (value.size != 0 && value.data == NULL)) {
        return false;
    }
    if (value.size != 0) memcpy(output, value.data, value.size);
    output[value.size] = '\0';
    return true;
}

static bool localize_manifest(const pxa_package_manifest_t *manifest, const char *locale,
                              pxa_host_package_metadata_t *metadata) {
    pxa_package_metadata_t resolved;
    if (pxa_package_metadata_resolve(
            manifest,
            (pxa_bytes_t){(const uint8_t *)locale, strlen(locale)},
            &resolved) != PXA_STATUS_OK) {
        return false;
    }
    return copy_package_metadata_text(
                  metadata->name, sizeof(metadata->name), resolved.name) &&
              copy_package_metadata_text(metadata->description,
                                         sizeof(metadata->description),
                                         resolved.description) &&
              copy_package_metadata_text(metadata->icon_path,
                                         sizeof(metadata->icon_path),
                                         resolved.icon_path);
}

#if defined(PXA_LAUNCHER_CACHE)
bool pxa_esp_host_localize_manifest(const pxa_package_manifest_t *manifest,
                                    char locale[64], pxa_host_package_metadata_t *metadata) {
    portENTER_CRITICAL(&g_process_state_lock);
    memcpy(locale, g_host.locale, sizeof(g_host.locale));
    portEXIT_CRITICAL(&g_process_state_lock);
    return locale[0] && localize_manifest(manifest, locale, metadata);
}
#endif

bool pxa_esp_host_resolve_package_metadata(
    const char *identity, const char *locale,
    pxa_host_package_metadata_t *metadata) {
    pxa_package_manifest_t *manifest = NULL;
    char root[PXA_ESP_HOST_MAX_PATH];
    pxa_posix_installer_result_t loaded = {
        .struct_size = sizeof(loaded), .root = root,
        .root_capacity = sizeof(root), .manifest = &manifest,
    };
    bool success = false;
    if (!g_host.initialized || identity == NULL || locale == NULL ||
        metadata == NULL) {
        return false;
    }
    memset(metadata, 0, sizeof(*metadata));
#if defined(PXA_LAUNCHER_CACHE)
    if (pxa_esp_package_store_take_metadata(identity, locale, metadata)) return true;
#endif
    /* Catalog localization uses the same single-read manifest snapshot as
     * launch preparation. Measure and parse under one installation lease. */
    if (!pxa_esp_package_store_prepare_metadata(identity, &loaded)) goto done;
    success = localize_manifest(manifest, locale, metadata);
done:
    free(loaded.manifest_workspace);
    free(loaded.encoded);
    return success;
}

bool pxa_esp_host_deploy_package(const char *identity) {
    return pxa_esp_host_deploy_package_detailed(identity, NULL);
}

bool pxa_esp_host_deploy_package_detailed(
    const char *identity, pxa_host_package_deploy_result_t *result) {
    pxa_esp_package_store_deploy_result_t store_result = {
        .status = PXA_STATUS_BAD_STATE,
        .stage = "host_unavailable",
    };
    if (!g_host.initialized || identity == NULL) {
        store_result.status = identity == NULL ? PXA_STATUS_INVALID_ARGUMENT
                                               : PXA_STATUS_BAD_STATE;
    } else {
        (void)pxa_esp_package_store_deploy_detailed(identity, &store_result);
    }
    if (result != NULL) {
        result->status = store_result.status;
        snprintf(result->stage, sizeof(result->stage), "%s",
                 store_result.stage != NULL ? store_result.stage : "unknown");
    }
    return store_result.status == PXA_STATUS_OK;
}

pxa_status_t pxa_esp_host_move_app_data(const char *from,const char *to) {
    if(!g_host.initialized || !from || !to || strlen(from)>=PXA_HOST_COMMAND_MAX_IDENTITY_BYTES ||
       strlen(to)>=PXA_HOST_COMMAND_MAX_IDENTITY_BYTES || xTaskGetCurrentTaskHandle()==g_host.runtime_task)
        return PXA_STATUS_INVALID_ARGUMENT;
    pxa_move_data_job_t *job=esp_alloc(sizeof(*job));
    if(!job)return PXA_STATUS_RESOURCE_LIMIT;
    memset(job,0,sizeof(*job));job->complete=xSemaphoreCreateBinary();
    if(!job->complete){free(job);return PXA_STATUS_RESOURCE_LIMIT;}
    strcpy(job->from,from);strcpy(job->to,to);job->references=2;job->status=PXA_STATUS_UNAVAILABLE;
    pxa_esp_host_command_t command={.type=PXA_ESP_HOST_CMD_MOVE_DATA};command.payload.move_data=job;
    if(!post_command(&command)){move_data_release(job);move_data_release(job);return PXA_STATUS_UNAVAILABLE;}
    pxa_status_t status=PXA_STATUS_UNAVAILABLE;
    if(xSemaphoreTake(job->complete,pdMS_TO_TICKS(10000))==pdTRUE)status=job->status;
    move_data_release(job);return status;
}
bool pxa_esp_host_manage_app(pxa_host_app_action_t action,
                             const char *identity) {
    pxa_esp_host_public_state_t public_state;
    if (!g_host.initialized || identity == NULL) return false;
    public_state_snapshot(&public_state);
    if (public_state.package_active &&
        strcmp(public_state.identity, identity) == 0) {
        return false;
    }
    switch (action) {
        case PXA_HOST_APP_ACTION_INSTALL:
            return pxa_esp_package_store_install(identity);
        case PXA_HOST_APP_ACTION_UNINSTALL:
            return pxa_esp_package_store_uninstall(identity);
        case PXA_HOST_APP_ACTION_ARCHIVE:
            return pxa_esp_package_store_archive(identity);
        case PXA_HOST_APP_ACTION_CLEAR_DATA:
            return pxa_esp_package_store_clear_data(identity);
        case PXA_HOST_APP_ACTION_ENABLE:
            return pxa_esp_package_store_set_enabled(identity, true);
        case PXA_HOST_APP_ACTION_DISABLE:
            return pxa_esp_package_store_set_enabled(identity, false);
        default:
            return false;
    }
}

typedef struct {
    pxa_host_app_permission_t *permissions;
    size_t capacity;
    size_t count;
} pxa_esp_host_permission_projection_t;

static bool project_public_permission(
    const pxa_esp_package_permission_info_t *permission, void *user_data) {
    pxa_esp_host_permission_projection_t *projection = user_data;
    pxa_host_app_permission_t *target;
    if (permission == NULL || projection == NULL ||
        projection->count >= projection->capacity) {
        return false;
    }
    target = &projection->permissions[projection->count++];
    memset(target, 0, sizeof(*target));
    snprintf(target->name, sizeof(target->name), "%s", permission->name);
    snprintf(target->scope, sizeof(target->scope), "%s", permission->scope);
    target->required = permission->required;
    target->granted = permission->granted;
    return projection->count < projection->capacity;
}

size_t pxa_esp_host_list_app_permissions(
    const char *identity, pxa_host_app_permission_t *permissions,
    size_t capacity) {
    pxa_esp_host_permission_projection_t projection;
    if (!g_host.initialized || identity == NULL || identity[0] == '\0')
        return 0;
    if (permissions == NULL && capacity == 0)
        return pxa_esp_package_store_permission_count(identity);
    if (permissions == NULL || capacity == 0) return 0;
    projection.permissions = permissions;
    projection.capacity = capacity;
    projection.count = 0;
    (void)pxa_esp_package_store_visit_permissions(
        identity, project_public_permission, &projection);
    return projection.count;
}

bool pxa_esp_host_set_permission(const char *identity,
                                 size_t permission_index, bool granted) {
    pxa_esp_host_command_t command;
    pxa_esp_host_public_state_t public_state;
    if (!g_host.initialized || identity == NULL) return false;
    public_state_snapshot(&public_state);
    if (public_state.package_active &&
        strcmp(public_state.identity, identity) == 0) {
        if (permission_index >= public_state.permission_count) return false;
        memset(&command, 0, sizeof(command));
        command.type = (uint8_t)PXA_ESP_HOST_CMD_PERMISSION_SET;
        command.payload.permission_set.permission_index =
            (uint16_t)permission_index;
        command.payload.permission_set.granted = granted ? 1u : 0u;
        snprintf(command.payload.permission_set.identity,
                 sizeof(command.payload.permission_set.identity), "%s",
                 identity);
        return post_command(&command) != 0;
    }
    return pxa_esp_package_store_set_permission(identity, permission_index,
                                                granted);
}

void pxa_esp_host_set_audio_sink(pxa_host_audio_submit_fn submit,
                                 pxa_host_audio_flush_fn flush,
                                 void *context) {
    pxa_esp_audio_set_sink(submit, flush, context);
}

void pxa_esp_host_set_audio_sound_track_sink(pxa_host_audio_sound_track_fn play,
    pxa_host_audio_sound_control_fn control, void *context) {
    pxa_esp_audio_set_sound_track_sink(play, control, context);
}

void pxa_esp_host_set_audio_sound_sink(pxa_host_audio_sound_fn play, void *context) {
    pxa_esp_audio_set_sound_sink(play,context);
}
void pxa_esp_host_set_audio_music_sink(const pxa_host_audio_music_sink_t *sink) {
    pxa_esp_audio_set_music_sink(sink);
}
void pxa_esp_host_audio_notify(void) { on_assets_completion_ready(NULL); }
void pxa_esp_host_io_notify(void) { on_assets_completion_ready(NULL); }

void pxa_esp_host_set_audio_asset_sink(
    pxa_host_audio_asset_play_fn play,
    pxa_host_audio_asset_control_fn control, void *context) {
    pxa_esp_audio_set_asset_sink(play, control, context);
}

#endif /* ESP_PLATFORM */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "pxa/window.h"
#include "pxa/ime.h"
#include "pxa/asset_object.h"
#include "pxa/audio_playback.h"
#include "pxa/audio.h"
#include "pxa/resource_budget.h"
#include "pxa/package.h"

#if defined(ESP_PLATFORM)

#ifdef __cplusplus
extern "C" {
#endif

/* Package metadata without LVGL resources. Suitable for non-UI clients. */
#define PXA_HOST_PACKAGE_ID_MAX 130
#define PXA_HOST_APP_ID_MAX 65
#define PXA_HOST_PACKAGE_NAME_MAX 64
#define PXA_HOST_PACKAGE_VERSION_MAX 32
#define PXA_HOST_PACKAGE_LOCALIZED_NAME_MAX 128
#define PXA_HOST_PACKAGE_DESCRIPTION_MAX 512
#define PXA_HOST_PACKAGE_ICON_PATH_MAX 256
#define PXA_HOST_PACKAGE_DEPLOY_STAGE_MAX 40
#define PXA_HOST_PUBLISHER_ROOT_BYTES 32
#define PXA_HOST_COMPONENT_ID_MAX 65
#define PXA_HOST_SYSTEM_SERVICE_ID UINT16_C(17)
#define PXA_HOST_RUNTIME_SERVICES_MAX 32
/* Borrowed immutable engine strings and copied admission capabilities. */
typedef struct {
    pxa_package_host_profile_t host;
    pxa_package_activation_profile_t activation;
    pxa_package_service_capability_t services[PXA_HOST_RUNTIME_SERVICES_MAX];
    uint32_t artifact_kinds;
    uint32_t unknown_features; /* Bits refer to service array indices. */
    uint16_t manifest_major, manifest_minor;
} pxa_host_runtime_info_t;
bool pxa_host_runtime_info(pxa_host_runtime_info_t *info);
#define PXA_HOST_SYSTEM_SERVICE_MAJOR UINT16_C(0)
#define PXA_HOST_SYSTEM_SERVICE_MINOR UINT16_C(1)
#define PXA_HOST_SYSTEM_INTENT_START UINT16_C(1)
#define PXA_HOST_SYSTEM_SERVICE_INVOKE UINT16_C(2)
#define PXA_HOST_SYSTEM_TOPIC_PUBLISH UINT16_C(3)
#define PXA_HOST_SYSTEM_TOPIC_SUBSCRIBE UINT16_C(4)
#define PXA_HOST_SYSTEM_TOPIC_UNSUBSCRIBE UINT16_C(5)
#define PXA_HOST_SYSTEM_SERVICE_REGISTER UINT16_C(6)
#define PXA_HOST_SYSTEM_SERVICE_UNREGISTER UINT16_C(7)
#define PXA_HOST_SYSTEM_SERVICE_COMPLETE UINT16_C(8)
#define PXA_HOST_SYSTEM_TOPIC_EVENT UINT16_C(0x8001)
#define PXA_HOST_SYSTEM_SERVICE_REQUEST UINT16_C(0x8002)

typedef struct {
    /* Canonical text key: <publisher-root-hex>:<app-id>. */
    char id[PXA_HOST_PACKAGE_ID_MAX];
    char app_id[PXA_HOST_APP_ID_MAX];
    char name[PXA_HOST_PACKAGE_NAME_MAX];
    char version[PXA_HOST_PACKAGE_VERSION_MAX];
    uint8_t publisher_root[PXA_HOST_PUBLISHER_ROOT_BYTES];
    bool has_publisher_root;
    bool built_in;
    bool installed;
    bool staged;
    bool enabled;
    bool has_private_data;
    bool active;
    uint8_t permission_count;
    uint8_t granted_permission_count;
    bool movable;
    bool resources_movable;
    bool legacy_storage;
    bool archived;
    bool ambiguous;
    uint64_t mount_epoch; /* Zero for the legacy installation layout. */
    uint32_t file_view_types;
    uint64_t package_bytes; /* Signed file sizes and manifest, zero if unavailable. */
    /* Boot-local installed manifest revision. Zero disables metadata reuse. */
    uint64_t metadata_revision;
} pxa_host_package_info_t;

typedef struct {
    char name[PXA_HOST_PACKAGE_LOCALIZED_NAME_MAX + 1u];
    char description[PXA_HOST_PACKAGE_DESCRIPTION_MAX + 1u];
    char icon_path[PXA_HOST_PACKAGE_ICON_PATH_MAX + 1u];
} pxa_host_package_metadata_t;

/* Deployment diagnostics are populated only by
 * pxa_host_deploy_package_detailed(). status is a pxa_status_t value. */
typedef struct {
    int32_t status;
    char stage[PXA_HOST_PACKAGE_DEPLOY_STAGE_MAX];
} pxa_host_package_deploy_result_t;

/* On-demand diagnostics. Resource counters cover allocations routed through
 * the shared budget; heap capability counters must be read separately. */
typedef struct {
    size_t current[PXA_MEMORY_CLASSES];
    size_t peak[PXA_MEMORY_CLASSES];
    size_t temporary_peak[PXA_MEMORY_CLASSES];
    size_t by_kind[PXA_MEMORY_KINDS][PXA_MEMORY_CLASSES];
    size_t fixed_bytes;
    uint64_t denied;
    uint64_t allocation_failures;
} pxa_host_resource_memory_snapshot_t;

typedef void (*pxa_host_icon_release_fn)(void *context);

typedef struct {
    const void *image_dsc;
    pxa_host_icon_release_fn release;
    void *release_context;
} pxa_host_icon_t;

typedef enum {
    PXA_HOST_APP_ACTION_INSTALL = 0,
    PXA_HOST_APP_ACTION_UNINSTALL,
    PXA_HOST_APP_ACTION_CLEAR_DATA,
    PXA_HOST_APP_ACTION_ENABLE,
    PXA_HOST_APP_ACTION_DISABLE,
    PXA_HOST_APP_ACTION_ARCHIVE, /* uninstall code, retain private data/grants */
} pxa_host_app_action_t;

/* Declared permission of an installed package. Entries keep manifest order, so
 * permission_index stays stable while the package remains installed. The text
 * buffer includes the NUL terminator. */
#define PXA_HOST_PERMISSION_TEXT_MAX 97

typedef struct {
    char name[PXA_HOST_PERMISSION_TEXT_MAX];
    char scope[PXA_HOST_PERMISSION_TEXT_MAX];
    bool required;
    bool granted;
} pxa_host_app_permission_t;

typedef enum {
    PXA_HOST_KEY_VOLUME_UP = 1,
    PXA_HOST_KEY_VOLUME_DOWN = 2,
    PXA_HOST_KEY_VOLUME_UP_RELEASED = 3,
    PXA_HOST_KEY_VOLUME_DOWN_RELEASED = 4,
} pxa_host_key_t;

typedef enum {
    PXA_HOST_COLOR_SCHEME_LIGHT = 0,
    PXA_HOST_COLOR_SCHEME_DARK,
} pxa_host_color_scheme_t;

typedef enum {
    PXA_HOST_RUNTIME_STARTED = 1,
    PXA_HOST_RUNTIME_START_FAILED,
    PXA_HOST_RUNTIME_STOPPED,
    PXA_HOST_RUNTIME_CLOSING, /* Back accepted, runtime teardown still pending. */
} pxa_host_runtime_event_t;

typedef void (*pxa_host_runtime_event_fn)(void *context,
                                          pxa_host_runtime_event_t event,
                                          const char *identity_key,
                                          uint64_t host_instance_id,
                                          uint8_t stop_reason);
typedef void (*pxa_host_catalog_changed_fn)(void *context);
typedef void (*pxa_host_window_changed_fn)(
    void *context, const char *identity_key,
    const pxa_window_configuration_t *configuration);
typedef bool (*pxa_host_launch_request_fn)(
    void *context,
    const uint8_t publisher_root[PXA_HOST_PUBLISHER_ROOT_BYTES],
    const char *identity_key);
typedef struct {
    uint8_t publisher_root[PXA_HOST_PUBLISHER_ROOT_BYTES];
    char app_id[PXA_HOST_APP_ID_MAX];
    char component_id[PXA_HOST_COMPONENT_ID_MAX];
    /* Opaque libpxa request-routing token; not part of system identity. */
    uint32_t runtime_component;
} pxa_host_system_caller_t;
typedef bool (*pxa_host_system_request_fn)(
    void *context, const pxa_host_system_caller_t *caller, uint16_t opcode,
    pxa_request_token_t request_token, const uint8_t *payload, size_t payload_size);

typedef struct {
    char identity[PXA_HOST_PACKAGE_ID_MAX];
    char name[PXA_HOST_PACKAGE_NAME_MAX];
} pxa_host_input_method_info_t;
size_t pxa_host_list_input_methods(pxa_host_input_method_info_t *methods, size_t capacity);
bool pxa_host_input_method_preferences(pxa_ime_preferences_t *preferences,bool save);
bool pxa_host_select_input_method(const char *identity);
bool pxa_host_selected_input_method(char *identity, size_t capacity);
bool pxa_host_input_method_managed(void *textarea);
bool pxa_host_focus_input_method(void *textarea);
/* UI task with the LVGL lock held. The borrowed root is valid only while
 * holding that lock. Keypad adapters confine focus to this active keyboard. */
void *pxa_host_input_method_navigation_root(void);
bool pxa_host_dismiss_input_method(void);
typedef struct {
    uint64_t count, queue_us, processing_us, queue_max_us, processing_max_us;
    uint64_t provider_load_us;
    uint32_t provider_steps, provider_step_max_us;
    uint32_t first_draw_ms, candidates_ready_ms;
    bool keyboard_drawn, candidates_ready;
} pxa_host_input_method_timing_t;
void pxa_host_input_method_timing(pxa_host_input_method_timing_t *output);

/* Public C facade over the ESP PXA host. */
bool pxa_host_initialize(void);
/* A retained Guest UI must not be parented to a disposable product screen.
 * Pass a persistent LVGL object, or NULL for the original active-screen policy.
 * The parent cannot be changed once the Host has initialized. */
bool pxa_host_initialize_with_ui_parent(void *parent);
bool pxa_host_start_runtime(void);
/* WOULD_BLOCK while the boot catalog is being assembled. */
pxa_status_t pxa_host_package_catalog_status(void);
bool pxa_host_scan_packages(void);
bool pxa_host_refresh_inbox(void);
bool pxa_host_stage_package_file(const char *source_path);
bool pxa_host_install_package_file(const char *source_path);
/* Queue a system-owned local install confirmation; performs no file I/O on
 * the caller/UI thread. true means accepted, not committed. */
bool pxa_host_request_install_package_file(const char *source_path);
/* Invoked once on the runtime owner after a successful enqueue. Never do
 * blocking work here. A rejected submission does not invoke completion. */
typedef void (*pxa_host_completion_fn)(void *context, pxa_status_t result);
pxa_status_t pxa_host_submit_install(const char *path, pxa_host_completion_fn completion,
                                     void *context);
/* A copied catalog entry identifies the exact installation. A non-null
 * permission index requests a grant change instead of an app action. */
pxa_status_t pxa_host_submit_management(const pxa_host_package_info_t *package,
    pxa_host_app_action_t action, const size_t *permission, bool granted,
    pxa_host_completion_fn completion, void *context);
bool pxa_host_install_package_file_for_identity(const char *,const uint8_t[32],const char *);
/* Epoch 0 uses the Host default placement, retaining an existing app volume. */
int32_t pxa_host_install_package_file_on_volume(const char *,uint64_t mount_epoch);
/* Physical private-image capacity reserved for a new app on a FAT volume. */
/* Initial physical private-storage estimate; logical save quota is separate. */
uint64_t pxa_host_package_private_capacity(void);
int32_t pxa_host_move_package_volume(const char *identity,uint64_t target_epoch,bool resume);
/* Queue native system placement UI; independent of any Guest lifetime. */
bool pxa_host_request_move_package(const char *identity);
bool pxa_host_request_move_resources(const char *identity);
/* Host-only synchronous progress on the operation thread. phase 0 polls;
 * phase 1 means both copying receipts are durable. Keep callbacks bounded;
 * do not re-enter package or volume operations. */
typedef void (*pxa_host_transfer_progress_fn)(void *,uint8_t phase);
int32_t pxa_host_move_package_volume_with_progress(const char *,uint64_t,bool,
    pxa_host_transfer_progress_fn,void *);
/* Trusted developer import of a completed /PXA/cache/store/.store-token.pxa;
 * validates publisher bytes before assigning the installed caller's cache
 * ownership. Subsequent installation still requires native confirmation. */
int32_t pxa_host_import_cached_package_file(const char *source,const char *owner,
    char *token,size_t capacity);

/* PXADB's reserved receiving directories are invisible until publication. */
bool pxa_host_publish_package_transfer(const char *app_id);
void pxa_host_discard_package_transfers(void);
/* A previous legacy Inbox cleanup failed, including during boot recovery. */
bool pxa_host_package_transfer_cleanup_pending(void);
/* PXA_STATUS_WOULD_BLOCK asks the transport to retry later, without waiting
 * for unrelated code/resource installation or boot recovery. */
int32_t pxa_host_try_discard_package_transfers(void);
size_t pxa_host_package_count(void);
size_t pxa_host_list_packages(pxa_host_package_info_t *packages,
                              size_t capacity);
/* Called under the catalog read lock. Copy borrowed fields in the visitor
 * and perform any host calls after enumeration returns. */
typedef void (*pxa_host_package_visitor_fn)(void *context, const pxa_host_package_info_t *package);
size_t pxa_host_visit_packages(bool input_methods_only, size_t capacity,
                               pxa_host_package_visitor_fn visit, void *context);
/* Managed catalog for UI callers. Never waits for a storage transaction.
 * Pass NULL for visit to count, or NULL for both visit and count to probe.
 * The visitor has the same borrowing and locking rules as above. */
pxa_status_t pxa_host_try_visit_packages(pxa_host_package_visitor_fn visit,
                                         void *context, size_t *count);
/* Includes disabled installed providers. NULL returns the filtered count. */
size_t pxa_host_list_input_method_packages(pxa_host_package_info_t *packages,
                                           size_t capacity);
bool pxa_host_resolve_package_metadata(
    const uint8_t publisher_root[PXA_HOST_PUBLISHER_ROOT_BYTES],
    const char *app_id, const char *locale,
    pxa_host_package_metadata_t *metadata);
#if defined(PXA_LAUNCHER_CACHE)
/* Display-only, owner-thread boot snapshot. It grants no registry entry,
 * launch, asset access or management action. A sync invalidates borrowed rows. */
typedef struct {
    uint8_t publisher_root[32], manifest_sha256[32];
    char app_id[PXA_HOST_APP_ID_MAX];
    char name[PXA_HOST_PACKAGE_LOCALIZED_NAME_MAX + 1u];
    char icon_path[PXA_HOST_PACKAGE_ICON_PATH_MAX + 1u];
} pxa_launcher_preview_t;
typedef const char *(*pxa_launcher_row_fn)(void *, size_t, pxa_launcher_preview_t *);
void pxa_host_launcher_sync(const char *locale, size_t count, void *context, pxa_launcher_row_fn row);
size_t pxa_host_launcher_preview_count(void);
const pxa_launcher_preview_t *pxa_host_launcher_preview(size_t index);
bool pxa_host_launcher_preview_icon(size_t index, uint8_t *pixels, uint32_t side, uint32_t stride);
void pxa_host_launcher_scan_finished(uint64_t epoch, bool success);
/* Owner-thread poll. 0 pending, 1 immutable BGRA until the next poll,
 * -1 unavailable. A zero side cancels a previous catalog generation. */
int pxa_host_launcher_poll(const char *identity, const char *relative,
                           const pxa_launcher_preview_t *preview, uint32_t side, const uint8_t **pixels);
bool pxa_host_launcher_thumbnail(const char *identity,const char *relative,uint8_t *pixels,
                                 uint32_t side,uint32_t stride,bool save);
#endif
bool pxa_host_load_package_icon_path(
    const uint8_t publisher_root[PXA_HOST_PUBLISHER_ROOT_BYTES],
    const char *app_id, const char *icon_path, pxa_host_icon_t *icon);
/* Subscribe to later catalog changes. Read the current snapshot separately. */
void pxa_host_set_catalog_changed_callback(
    pxa_host_catalog_changed_fn callback, void *context);
void pxa_host_set_launch_request_callback(
    pxa_host_launch_request_fn callback, void *context);
void pxa_host_set_window_changed_callback(
    pxa_host_window_changed_fn callback, void *context);
bool pxa_host_request_launch(const char *identity_key);
/* LVGL owner only. Clears the launch animation so system navigation can
 * continue without waiting for the Guest to finish starting. */
void pxa_host_interrupt_launch_animation(void);
/* Resolves an installed app ID and requests that its active runtime stops. */
bool pxa_host_request_stop(const char *identity_key);
/* Management clients can wait briefly for a slot. This does not wait for
 * teardown, or block the UI and runtime stop paths. */
pxa_status_t pxa_host_request_stop_status(const char *identity_key);
bool pxa_host_runtime_launch(const char *identity_key);
bool pxa_host_runtime_launch_app(
    const uint8_t publisher_root[PXA_HOST_PUBLISHER_ROOT_BYTES],
    const char *app_id);
bool pxa_host_runtime_back(void);
bool pxa_host_runtime_stop(const char *identity_key);
bool pxa_host_runtime_stop_with_reason(const char *identity_key,
                                       uint64_t host_instance_id,
                                       uint8_t reason);
/* Matches the Package activation even if its UI component has exited while
 * background Work components are still running. */
bool pxa_host_runtime_is_instance_active(const char *identity_key,
                                          uint64_t host_instance_id);
/* Thread-safe UI lifecycle gates. The Host coalesces changes and reliably
 * delivers the resulting foreground/background event on its runtime task. */
bool pxa_host_runtime_set_app_foreground(const char *identity_key,
                                         uint64_t host_instance_id,
                                         bool foreground);
bool pxa_host_set_display_interactive(bool interactive);
/* Must be called from a task other than the PXA runtime task. Gives the UI
 * component a bounded background/save phase before board power is cut. */
bool pxa_host_prepare_shutdown(uint32_t timeout_ms);
bool pxa_host_active_identity(char *identity, size_t capacity);
bool pxa_host_deploy_package(const char *identity_key);
bool pxa_host_deploy_package_detailed(
    const char *identity_key, pxa_host_package_deploy_result_t *result);
/* PXADB administration only; exact publisher-qualified identities, idle owner.
 * data/ moves atomically without overwriting; capability grants stay separate. */
int32_t pxa_host_move_app_data(const char *from,const char *to);
/* Read-only Settings accounting for the selected installed or archived home. */
int32_t pxa_host_private_usage_path(const char *identity, char *path, size_t capacity);
/* Host native absolute private root and media path relative to selected volume.
 * These are developer tooling paths, never Guest capabilities. */
int32_t pxa_host_app_storage_paths(const char *identity,char *private_root,size_t private_capacity,
                                  char *media_relative,size_t media_capacity);
bool pxa_host_manage_app(pxa_host_app_action_t action,
                         const char *identity_key);
/* Two-phase enumeration like pxa_host_list_packages: permissions == NULL
 * returns the declared permission count without touching capacity. */
size_t pxa_host_list_app_permissions(const char *identity_key,
                                     pxa_host_app_permission_t *permissions,
                                     size_t capacity);
/* Applies one declared permission; permission_index matches the list above. */
bool pxa_host_set_app_permission(const char *identity_key,
                                 size_t permission_index, bool granted);
bool pxa_host_ready(void);
/* Read-only, bounded retained UI diagnostics. NULL/0 queries size; actual
 * bytes exclude the terminating NUL. Password values are never exported. */
pxa_status_t pxa_host_inspect_ui(char *output, size_t capacity, size_t *size);
bool pxa_host_resource_memory_snapshot(
    pxa_host_resource_memory_snapshot_t *snapshot);
/* Sample the Guest maintenance and watchdog timers without waking the runtime. */
void pxa_host_guest_timers(bool *maintenance, bool *watchdog);
bool pxa_host_is_active(const char *identity_key);
bool pxa_host_captures_volume_keys(void);
bool pxa_host_post_key(pxa_host_key_t key);
/* Thread-safe. Active and subsequently launched UI components inherit it. */
bool pxa_host_set_color_scheme(pxa_host_color_scheme_t color_scheme);
bool pxa_host_set_ui_palette(const uint32_t rgba[10]);
bool pxa_host_set_ui_palette_extended(const uint32_t rgba[32]);
/* Native controls use the shell's already density-adapted theme metrics.
 * A zero radius is valid for square-corner themes. */
bool pxa_host_set_ui_metrics(uint16_t base_spacing_px, uint16_t base_radius_px);
/* Borrow reference UI fonts for native dialogs. Set during shell setup and
 * clear after closing dialogs, before the shell releases its fonts. */
struct _lv_font_t;
void pxa_host_set_dialog_fonts(const struct _lv_font_t *body, const struct _lv_font_t *label,
                               const struct _lv_font_t *caption, const struct _lv_font_t *title);
/* Call before starting the runtime. Borrowed LVGL fonts remain owned by the
 * native product and must outlive it. Used when the system TTF is unavailable,
 * allowing small internal-storage products to reuse their existing CJK font. */
bool pxa_host_set_ui_fallback_fonts(const void *text_font, const void *title_font);
/* Thread-safe locale snapshot used for startup configuration and subsequent
 * configuration events. locale is a canonical BCP 47 tag. */
bool pxa_host_set_locale(const char *locale, uint8_t text_direction);
/* Thread-safe display metrics handed to guest applications. safe_insets is
 * the physical safe area (cutouts, rounded corners); system_bar_insets is the
 * screen region covered or reserved by status/navigation chrome, including
 * the Home and Back gesture strips in gesture navigation mode. Both use
 * logical pixels and may be updated when chrome visibility changes. */
bool pxa_host_set_window_insets(const pxa_window_insets_t *safe_insets,
                                const pxa_window_insets_t *system_bar_insets);
/* Shape values match the PXSYS display profile. Radii are TL, TR, BR, BL. */
bool pxa_host_set_display_geometry(uint32_t shape, const uint16_t radii[4]);
/* Runtime events originate on the PXA worker. The consumer must marshal them
 * before mutating thread-confined application-system state. */
void pxa_host_set_runtime_event_callback(pxa_host_runtime_event_fn callback,
                                         void *context);
/* System requests originate on the PXA worker. The callback must copy the
 * request and marshal it to the application-system owner thread. */
void pxa_host_set_system_request_callback(pxa_host_system_request_fn callback,
                                          void *context);
/* Thread-safe completion; payload is copied before this function returns.
 * caller is the one the request callback received. */
bool pxa_host_complete_system_request(const pxa_host_system_caller_t *caller,
                                      pxa_request_token_t request_token, int32_t status,
                                      const void *payload,
                                      size_t payload_size);
/* Thread-safe unsolicited event delivery; payload is copied. */
bool pxa_host_post_system_event(const pxa_host_system_caller_t *caller,
                                uint16_t opcode, pxa_request_token_t request_token,
                                const void *payload,
                                size_t payload_size);
bool pxa_host_post_app_system_event(const char *identity_key, uint16_t opcode,
                                    const void *payload, size_t payload_size);

#define PXA_HOST_SYSTEM_INTENT_EVENT UINT16_C(0x8003)
#define PXA_HOST_SYSTEM_CONFIGURATION_EVENT UINT16_C(0x8004)
#define PXA_HOST_SYSTEM_LIFECYCLE_EVENT UINT16_C(0x8005)
#define PXA_HOST_SYSTEM_LIFECYCLE_BACKGROUND UINT8_C(0)
#define PXA_HOST_SYSTEM_LIFECYCLE_FOREGROUND UINT8_C(1)

#define PXA_HOST_CONTROLLER_UP (UINT32_C(1) << 0)
#define PXA_HOST_CONTROLLER_DOWN (UINT32_C(1) << 1)
#define PXA_HOST_CONTROLLER_LEFT (UINT32_C(1) << 2)
#define PXA_HOST_CONTROLLER_RIGHT (UINT32_C(1) << 3)
#define PXA_HOST_CONTROLLER_A (UINT32_C(1) << 4)
#define PXA_HOST_CONTROLLER_B (UINT32_C(1) << 5)
#define PXA_HOST_CONTROLLER_START (UINT32_C(1) << 6)
#define PXA_HOST_CONTROLLER_SELECT (UINT32_C(1) << 7)
#define PXA_HOST_CONTROLLER_X (UINT32_C(1) << 8)
#define PXA_HOST_CONTROLLER_Y (UINT32_C(1) << 9)
#define PXA_HOST_CONTROLLER_L (UINT32_C(1) << 10)
#define PXA_HOST_CONTROLLER_R (UINT32_C(1) << 11)
#define PXA_HOST_CONTROLLER_BUTTON_MASK UINT32_C(0xfff)

/* Foreground root subscription, independent of Surface/Canvas visibility. */
bool pxa_host_accepts_controller_input(void);

bool pxa_host_post_controller_state(uint8_t controller, bool connected,
                                    uint32_t buttons);
/* An external pad owns controller 0 while connected. The board's normal
 * controller reports resume after the external pad disconnects. */
bool pxa_host_post_external_controller_state(bool connected, uint32_t buttons);
bool pxa_host_post_external_gamepad(bool connected, uint32_t buttons,
                                    uint32_t stick_buttons, uint8_t sticks,
                                    const int16_t axes[4]);
bool pxa_host_external_controller_connected(void);

/* The application owns the physical audio renderer. The PXA host invokes
 * these callbacks from its audio worker after a Guest PCM frame is copied
 * out of Wasm memory. */
typedef bool (*pxa_host_audio_submit_fn)(void *context, uint8_t voice,
                                         const int16_t *pcm, size_t samples);
typedef void (*pxa_host_audio_flush_fn)(void *context, uint8_t voice);
void pxa_host_set_audio_sink(pxa_host_audio_submit_fn submit,
                             pxa_host_audio_flush_fn flush,
                             void *context);

/* Prepared short sound, borrowed during this call. Accepted playback retains
 * the object, whose cache pin guarantees deferred worker reclamation. */
typedef bool (*pxa_host_audio_sound_fn)(void *,uint8_t,pxa_asset_object_t *,int16_t);
void pxa_host_set_audio_sound_sink(pxa_host_audio_sound_fn,void *);
typedef bool (*pxa_host_audio_sound_track_fn)(void *, uint8_t, pxa_asset_object_t *, const pxa_audio_sound_options_t *);
typedef bool (*pxa_host_audio_sound_control_fn)(void *, uint8_t, const pxa_audio_sound_control_t *);
void pxa_host_set_audio_sound_track_sink(pxa_host_audio_sound_track_fn,
    pxa_host_audio_sound_control_fn, void *);

/* Asset callbacks run on the PXA runtime stack and must only copy/enqueue the
 * command. The absolute package path is valid only until play returns. */
typedef bool (*pxa_host_audio_asset_play_fn)(
    void *context, uint8_t voice, const char *absolute_path, bool loop,
    int16_t gain_db_q8);
typedef bool (*pxa_host_audio_asset_control_fn)(
    void *context, uint8_t voice, uint8_t action, int16_t gain_db_q8);
void pxa_host_set_audio_asset_sink(
    pxa_host_audio_asset_play_fn play,
    pxa_host_audio_asset_control_fn control, void *context);

typedef struct {
    void *context;
    pxa_status_t (*play)(void *, uint8_t voice, uint64_t session, const char *,
        bool loop, int16_t gain, bool paused, uint64_t *instance);
    pxa_status_t (*peek)(void *, pxa_audio_playback_event_t *);
    pxa_status_t (*consume)(void *, const pxa_audio_playback_event_t *);
    void (*close)(void *, uint64_t session);
    pxa_host_audio_asset_control_fn control;
} pxa_host_audio_music_sink_t;
void pxa_host_set_audio_music_sink(const pxa_host_audio_music_sink_t *);
/* Worker-safe signal only; never delivers Guest events on the audio task. */
void pxa_host_audio_notify(void);
/* Worker-safe completion signal. Service polling and Guest delivery stay on
 * the runtime owner task. Publish the result before calling this function. */
void pxa_host_io_notify(void);

#ifdef __cplusplus
}
#endif

#endif

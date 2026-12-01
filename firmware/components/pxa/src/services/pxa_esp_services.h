#ifndef PXA_ESP_SERVICES_H
#define PXA_ESP_SERVICES_H

#include <stddef.h>
#include <stdint.h>
#include <pthread.h>

#include "pxa/audio.h"
#include "pxa/assets.h"
#include "pxa/device.h"
#include "pxa/fs.h"
#include "pxa/game_render.h"
#include "pxa/surface.h"
#include "pxa/ipc.h"
#include "pxa/lease.h"
#include "pxa/log.h"
#include "pxa/net.h"
#include "pxa/package.h"
#include "pxa/permission.h"
#include "pxa/posix/pxa_posix_fs.h"
#include "pxa/posix/pxa_posix_scheduler_store.h"
#include "pxa/posix/pxa_posix_storage.h"
#include "pxa/scheduler.h"
#include "pxa/sensor.h"
#include "pxa/haptics.h"
#include "pxa/video.h"
#include "pxa/storage.h"
#include "pxa/ui.h"
#include "pxa/window.h"

#ifdef ESP_PLATFORM
#include "pxa_bluetooth.h"
#if PXA_GUEST_BLUETOOTH
#include "pxa/pxa_esp_bluetooth.h"
#endif
#endif
#include "pxa_esp_net.h"
#include "pxa_esp_fs_roots.h"
#include "pxa_esp_app_storage.h"
#if PXA_ENABLE_WIFI_LOCATION
#include <pxa_ext/wifi_location.h>
#endif
#if PXA_ENABLE_PERIPHERALS
#include <pxa/pxa_peripherals.h>
#endif
#if PXA_ENABLE_VOICE_TRIGGER
#include <pxa/pxa_voice_trigger.h>
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define PXA_ESP_SERVICES_MAX_COMPONENT_ID_BYTES 65

typedef struct {
    pxa_ui_service_t *ui;
    void *ui_workspace;

    pxa_permission_service_t *permission;
    void *permission_workspace;
    pxa_permission_declaration_t *declarations;
    uint16_t declaration_count;

    pxa_fs_service_t *fs;
    void *fs_workspace;
    void *fs_atomic_workspace;
    pthread_mutex_t fs_mutex;
    uint8_t fs_mutex_ready, fs_worker_active;
    pxa_posix_fs_t *posix_fs;
    void *posix_fs_workspace;
    pxa_fs_backend_t fs_backend;
    pxa_esp_fs_roots_t *fs_roots;

    pxa_storage_service_t *storage;
    void *storage_workspace;
    void *storage_async_workspace;
    uint8_t storage_worker_active;
    uint8_t storage_mutex_ready;
    pthread_mutex_t storage_mutex;
    pxa_posix_storage_t *posix_storage;
    void *posix_storage_workspace;
    pxa_storage_backend_t storage_backend;
    pxa_storage_backend_t loaded_storage_backend;
    pxa_posix_storage_config_t storage_config;
    void *storage_allocator_context;
    void *(*storage_allocate)(void *context, size_t size);

    pxa_ipc_broker_t *ipc;
    void *ipc_workspace;

    pxa_lease_service_t *lease;
    void *lease_workspace;

    pxa_log_service_t *log;
    void *log_workspace;

    pxa_sensor_service_t *sensor;
    void *sensor_workspace;
    pxa_haptics_service_t *haptics;
    void *haptics_workspace;
#if PXA_GUEST_BLUETOOTH
    pxa_bluetooth_service_t *bluetooth;
#endif
    pxa_video_service_t *video;
    void *video_workspace;
#if PXA_ENABLE_WIFI_LOCATION
    pxa_wl_service_t *wifi_location;
    void *wifi_location_workspace;
#endif
#if PXA_ENABLE_PERIPHERALS
    pxa_peripherals_service_t *peripherals;
    void *peripherals_workspace;
#endif
#if PXA_ENABLE_VOICE_TRIGGER
    pxa_vt_service_t *voice_trigger;
    void *voice_trigger_workspace;
#endif

    pxa_device_service_t *device;
    void *device_workspace;

    pxa_net_service_t *net;
    void *net_workspace;

    pxa_audio_service_t *audio;
    void *audio_workspace;

    pxa_surface_service_t *surface;
    void *surface_workspace;

    pxa_assets_service_t *assets;
    void *assets_workspace;
    uint8_t assets_backend_active;

    pxa_game_render_service_t *game_render;
    void *game_render_workspace;

    pxa_scheduler_service_t *scheduler;
    void *scheduler_workspace;
    pxa_posix_scheduler_store_t *scheduler_store;
    void *scheduler_store_workspace;

    pxa_window_service_t *window;
    void *window_workspace;

    char (*job_components)[PXA_ESP_SERVICES_MAX_COMPONENT_ID_BYTES];
    pxa_bytes_t *job_component_ids;
    uint16_t job_component_count;
} pxa_esp_services_t;

typedef void *(*pxa_esp_services_allocate_fn)(void *context, size_t size);

typedef enum {
    PXA_ESP_SERVICES_ISSUE_NONE = 0,
    PXA_ESP_SERVICES_ISSUE_INVALID_PERMISSIONS,
    PXA_ESP_SERVICES_ISSUE_REQUIRED_PERMISSION_DENIED,
    PXA_ESP_SERVICES_ISSUE_INVALID_JOB,
} pxa_esp_services_issue_t;

typedef struct {
    pxa_runtime_t *runtime;
    const pxa_package_manifest_t *manifest;
    const char *identity;
    const char *package_root;
    const char *private_root; /* trusted resolved path, activation only */
    /* Borrowed activation session, shared by FS/KV and all app components.
     * Takes precedence over legacy paths. Close after services_destroy(). */
    pxa_esp_app_storage_t *app_storage;
    const char *media_relative; /* trusted fixed media or immutable signed generation, activation only */
    uint64_t media_mount_epoch;
    void *assets_notify_context;
    void (*assets_notify)(void *context);
    void *allocator_context;
    pxa_esp_services_allocate_fn allocate;
    void *permission_prompt_context;
    pxa_permission_prompt_fn permission_prompt;
    void *net_notify_context;
    pxa_esp_net_notify_fn net_notify;
    void *work_context;
    pxa_work_complete_fn complete_work;
    pxa_work_cancel_fn cancel_work;
    uint64_t work_epoch;
    pxa_ui_color_scheme_t color_scheme;
    /* Real primary display metrics; zero falls back to the legacy default. */
    uint32_t primary_width;
    uint32_t primary_height;
    uint32_t density_q16;
    uint32_t safe_insets[4];
    uint32_t display_shape;
    uint32_t corner_radii[4];
    uint32_t system_bar_insets[4];
    uint32_t system_gesture_insets[4];
} pxa_esp_services_config_t;

typedef struct {
    const char *stage;
    pxa_esp_services_issue_t issue;
} pxa_esp_services_result_t;

pxa_status_t pxa_esp_services_initialize(
    pxa_esp_services_t *services, const pxa_esp_services_config_t *config,
    pxa_esp_services_result_t *result);
void pxa_esp_services_destroy(pxa_esp_services_t *services);

#ifdef __cplusplus
}
#endif

#endif

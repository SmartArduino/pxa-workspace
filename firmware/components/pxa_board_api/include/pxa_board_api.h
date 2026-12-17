#ifndef PXA_BOARD_API_H
#define PXA_BOARD_API_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <lvgl.h>
#include <pxa/pxa_port.h>
#include <pxsys/reference_lvgl.h>
#include <pxsys/standard_system.h>
#include <pxa_system_clock.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Board ports describe hardware capabilities only. The callbacks are control
 * plane operations; framebuffer, DMA and audio hot paths remain board-owned.
 */
typedef struct {
    uint32_t struct_size;
    void* context;
    bool (*initialize)(void* context);
    lv_display_t* (*display)(void* context);
    void (*display_profile)(void* context, pxsys_display_profile_t* output);
    pxsys_status_t (*set_network_enabled)(void* context,
                                          pxsys_network_type_t network,
                                          uint8_t enabled);
    pxsys_status_t (*set_level)(void* context, pxsys_level_control_t control,
                                uint8_t percent);
    /* Optional persistent diagnostics settings. The board owns the final
     * framebuffer composition, so the system UI only calls this control API. */
    bool (*performance_get)(void* context,
                            pxsys_reference_performance_option_t option);
    bool (*performance_set)(void* context,
                            pxsys_reference_performance_option_t option,
                            bool enabled);
    /* reference_ui is NULL when the product disables CONFIG_PXSYS_REFERENCE_UI. */
    void (*system_ready)(void* context, pxsys_standard_system_t* system,
                         pxsys_reference_lvgl_t* reference_ui);
    void (*show_initial_frame)(void* context);
    bool (*configure_diagnostics)(void* context);
    bool (*capture_displayed_rgb565)(void* context, uint16_t* pixels,
                                     size_t pixel_count);
    /* Idle dim affects only the physical backlight, not the saved level. */
    void (*set_idle_dim)(void* context, bool enabled, uint8_t percent);
    /* Called on the LVGL thread after the reference UI has locked. */
    void (*idle_screen_off)(void* context);
    bool (*lock_display)(void* context, uint32_t timeout_ms);
    void (*unlock_display)(void* context);
    /* Optional: board initialization can show a boot frame before mounting
     * storage. Such a board must not depend on mounted product files here. */
    bool initialize_before_storage;
    /* Quarter turns from the board's native reading orientation. The setter
     * runs under lock_display + LVGL lock and must finish input cancellation
     * and buffer handoff before returning. Zero mask means native-only. */
    uint8_t supported_rotations;
    bool (*set_display_rotation)(void* context, uint8_t rotation);
    /* Optional one-time mount work on the PXA runtime task before discovery.
     * The system shell has already presented its first frame. */
    void (*prepare_catalog_storage)(void* context);
    /* Wake a dark screen on the LVGL thread. True consumes this key sequence. */
    bool (*wake_for_gamepad)(void* context);
    /* Optional marker for the next complete launcher page sent to the panel. */
    void (*launcher_page_ready)(size_t apps, bool preview);
} pxa_board_port_t;

typedef pxa_port_display_t pxa_board_display_state_t;
bool pxa_board_display_get_state(pxa_board_display_state_t* output);
bool pxa_board_display_set_orientation(uint8_t preference);
void pxa_board_display_attach_system(pxsys_standard_system_t* system);

/* Merge platform services into the fresh board snapshot before publishing. */
bool pxa_board_update_status(pxsys_system_status_snapshot_t* snapshot);

bool pxa_board_register(const pxa_board_port_t* port);
const pxa_board_port_t* pxa_board_current(void);

/* Read before starting Wi-Fi. Missing or invalid settings default to enabled.
 * Save explicit switch/provisioning requests before changing the radio state. */
bool pxa_board_wifi_get_enabled(void);
bool pxa_board_wifi_set_enabled(bool enabled);

/* Shared NVS-backed diagnostics preference used by every board port. */
bool pxa_board_performance_get(pxsys_reference_performance_option_t option);
bool pxa_board_performance_set(pxsys_reference_performance_option_t option,
                               bool enabled);
/* Count one successfully displayed content frame, outside interrupt context.
 * Diagnostic-only redraws must not feed this counter. */
void pxa_board_performance_note_frame(void);
/* Sample approximately once a second. Safe alongside completion callbacks;
 * calling this while idle publishes zero without generating a content frame. */
uint32_t pxa_board_performance_refresh(void);
void pxa_board_performance_set_light_theme(bool light);
enum {
    PXA_BOARD_PERFORMANCE_OVERLAY_WIDTH = 126,
    PXA_BOARD_PERFORMANCE_OVERLAY_HEIGHT = 16,
};
void pxa_board_performance_draw_rgb565(uint16_t* pixels, uint16_t viewport_width,
                                       uint16_t viewport_height, uint32_t stride,
                                       int32_t origin_x, int32_t origin_y,
                                       uint16_t width, uint16_t height,
                                       bool byte_swapped);
/* Pai Touch presents into an already transposed, byte-swapped panel buffer.
 * Its rotation and transfer times are averages from the board's existing sample. */
void pxa_board_performance_draw_panel_rgb565(uint16_t* pixels, uint16_t width,
                                             uint16_t height, uint32_t fps_x10,
                                             uint32_t rotate_us, uint32_t transfer_us);

#ifdef __cplusplus
}
#endif

#endif

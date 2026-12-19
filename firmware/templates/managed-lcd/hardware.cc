#include "hardware.h"
#include "pxa_board_config.h"
#include <pxa_board_common/lvgl_display.h>

#error PXA_BOARD_BRINGUP_REQUIRED: implement panel power, bus and input

namespace {
using namespace pxa_board_common;
constexpr DrawBuffers buffers{board_config::width, board_config::height,
                              CONFIG_PXA_LCD_BUFFER_LINES, CONFIG_PXA_LCD_BUFFER_COUNT};
static_assert(buffers.valid(), "Check draw buffer lines and count");

bool StartPanel(Panel& panel) {
    // Set panel.handle, SPI panel.io, orientation and byte order from your BSP.
    // The SPI bus must allow at least buffers.transfer_bytes() per transfer.
    return StartBoardPanel(panel, buffers.transfer_bytes());
}

bool StartInput(lv_display_t* display) {
    // Register a real input device here, or explicitly accept display-only operation.
    return StartBoardInput(display);
}
}  // namespace

lv_display_t* StartHardware() {
    Panel panel;
    if (!StartPanel(panel)) return nullptr;
    lvgl_port_cfg_t port = ESP_LVGL_PORT_INIT_CONFIG();
    port.task_stack = 16384;
    if (lvgl_port_init(&port) != ESP_OK) return nullptr;
    auto* display = AddDisplay<LcdBus::@BUS@>(panel, buffers);
    if (!display) {
        lvgl_port_deinit();
        return nullptr;
    }
    if (!StartInput(display)) {
        lvgl_port_remove_disp(display);
        lvgl_port_deinit();
        return nullptr;
    }
    return display;
}

bool LockDisplay(void*, uint32_t timeout_ms) { return lvgl_port_lock(timeout_ms); }
void UnlockDisplay(void*) { lvgl_port_unlock(); }

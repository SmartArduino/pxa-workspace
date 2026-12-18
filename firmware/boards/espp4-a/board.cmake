set(PXA_BOARD_TARGET "esp32p4")
set(PXA_BOARD_BLUETOOTH_DEFAULT ON)
set(PXA_BOARD_COMPONENT "espp4-a")
set(PXA_BOARD_COPY_PIXELS espp4_a_copy_frame)
set(PXA_BOARD_COPY_ROWS espp4_a_copy_video_rows)
# Give TLS receive work a time slice alongside the H.264 front end.
set(PXA_BOARD_NET_TASK_PRIORITY 5)
set(PXA_BOARD_SYSTEM_FONT "p4")
set(PXA_BOARD_BT_NAME "PXA ESPP4-A")
set(PXA_BOARD_BT_P4_WIRELESS ON)
set(PXA_BOARD_HOST_FEATURES ENCODED_AUDIO BUFFERED_PCM RASTER_IRAM ALPHA_CANVAS_REFRESH HTTP_REUSE IME_SYSTEM_FONTS RENDER_PGO)
set(PXA_BOARD_ENABLE_PERIPHERALS ON)
set(PXA_BOARD_BOOTLOADER_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/bootloader_components")
if(NOT DEFINED ENV{ESPTOOL_WRAPPER} OR "$ENV{ESPTOOL_WRAPPER}" STREQUAL "")
    set(ENV{ESPTOOL_WRAPPER} "${CMAKE_CURRENT_LIST_DIR}/tools/usb_esptool.py")
endif()
# The module's SDIO radio is not an ESP-Hosted slave. Keep its unmodified
# supplier component private to this board's dependency graph.
list(APPEND EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/vendor/p4_wireless")

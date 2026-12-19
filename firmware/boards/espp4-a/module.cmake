# Both carriers use the module's DSI path, bitmap fonts and SDIO radio.
set(PXA_BOARD_COPY_PIXELS espp4_a_copy_frame)
set(PXA_BOARD_COPY_ROWS espp4_a_copy_video_rows)
set(PXA_BOARD_SYSTEM_FONT "p4")
set(PXA_BOARD_BT_P4_WIRELESS ON)
set(PXA_BOARD_ENABLE_PERIPHERALS ON)
# This is the module's native radio, not an ESP-Hosted slave.
list(APPEND EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/vendor/p4_wireless")

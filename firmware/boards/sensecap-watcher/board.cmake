# Board metadata read before ESP-IDF discovers components.
set(PXA_BOARD_TARGET "esp32s3")
# ESP-IDF component exporting pxa_board_selected() for this board profile.
set(PXA_BOARD_COMPONENT "sensecap-watcher")
set(PXA_BOARD_HOST_FEATURES OPTIMIZE_RASTER OPTIMIZE_WAMR_CALLS RENDER_PGO)
set(PXA_BOARD_ENABLE_PERIPHERALS ON)

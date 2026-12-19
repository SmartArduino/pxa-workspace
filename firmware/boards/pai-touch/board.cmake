# Board metadata read before ESP-IDF discovers components.
set(PXA_BOARD_TARGET "esp32s3")
set(PXA_BOARD_BLUETOOTH_DEFAULT ON)
# ESP-IDF component exporting pxa_board_selected() for this board profile.
set(PXA_BOARD_COMPONENT "pai-touch")
set(PXA_BOARD_RUNTIME_BEFORE_PXADB "ON")
set(PXA_BOARD_BT_NAME "PXA Pai Touch")
set(PXA_BOARD_ENABLE_PERIPHERALS ON)
if(NOT DEFINED PXA_ENABLE_VOICE_TRIGGER)
    set(PXA_ENABLE_VOICE_TRIGGER ON)
endif()
set(PXA_BOARD_WIFI_LOCATION_DEFAULT ON)

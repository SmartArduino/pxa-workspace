set(PXA_BLUETOOTH_DISCOVERY "AUTO" CACHE STRING "Native Bluetooth discovery profile (AUTO, ON or OFF)")
set_property(CACHE PXA_BLUETOOTH_DISCOVERY PROPERTY STRINGS AUTO ON OFF)
if(NOT PXA_BLUETOOTH_DISCOVERY MATCHES "^(AUTO|ON|OFF)$")
    message(FATAL_ERROR "PXA_BLUETOOTH_DISCOVERY must be AUTO, ON or OFF")
endif()
# Resolve the board default for this configure without changing the cached
# user choice. Partition profiles and backend validation use the same value.
if(PXA_BLUETOOTH_DISCOVERY STREQUAL "AUTO" AND PXA_BOARD_BLUETOOTH_DEFAULT)
    set(PXA_BLUETOOTH_DISCOVERY "ON")
endif()
if(PXA_BLUETOOTH_DISCOVERY STREQUAL "ON")
    if(NOT PXA_BOARD_TARGET MATCHES "^(esp32s3|esp32s31)$" AND NOT PXA_BOARD_COMPONENT STREQUAL "espp4-a")
        message(FATAL_ERROR "Bluetooth discovery requires an ESP32-S3, ESP32-S31 or ESPP4-A radio backend")
    endif()
    list(APPEND SDKCONFIG_DEFAULTS
        "${CMAKE_CURRENT_LIST_DIR}/${PXA_BOARD_TARGET}.defaults")
endif()

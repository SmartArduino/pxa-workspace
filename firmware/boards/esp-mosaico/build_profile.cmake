if(PXA_BLUETOOTH_DISCOVERY STREQUAL "ON")
    include("${CMAKE_CURRENT_LIST_DIR}/../../cmake/bluetooth/compact.cmake")
    list(APPEND SDKCONFIG_DEFAULTS "${CMAKE_CURRENT_LIST_DIR}/sdkconfig.bluetooth.defaults")
endif()

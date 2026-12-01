option(PXA_GAMEKIT2_LARGE_APP "Provision GameKit 2 with a larger app partition (moves LittleFS)" OFF)
if(PXA_GAMEKIT2_LARGE_APP)
    list(APPEND SDKCONFIG_DEFAULTS "${CMAKE_CURRENT_LIST_DIR}/sdkconfig.large-app.defaults")
elseif(PXA_BLUETOOTH_DISCOVERY STREQUAL "ON")
    list(APPEND SDKCONFIG_DEFAULTS "${CMAKE_CURRENT_LIST_DIR}/sdkconfig.stock-bluetooth.defaults")
endif()

function(pxa_gamekit2_check_build_profile)
    set(large_layout "boards/doit-gamekit-2/partitions-large-app.csv")
    if((PXA_GAMEKIT2_LARGE_APP AND NOT CONFIG_PARTITION_TABLE_CUSTOM_FILENAME STREQUAL large_layout)
       OR (NOT PXA_GAMEKIT2_LARGE_APP AND CONFIG_PARTITION_TABLE_CUSTOM_FILENAME STREQUAL large_layout))
        message(FATAL_ERROR "Existing sdkconfig overrides the GameKit 2 partition layout. Use a separate PXA_FIRMWARE_BUILD_ROOT.")
    endif()
    if(NOT PXA_GAMEKIT2_LARGE_APP AND PXA_BLUETOOTH_DISCOVERY STREQUAL "ON" AND
       (NOT CONFIG_COMPILER_OPTIMIZATION_SIZE OR NOT CONFIG_COMPILER_OPTIMIZATION_ASSERTIONS_SILENT
        OR NOT CONFIG_COMPILER_OPTIMIZATION_CHECKS_SILENT))
        message(FATAL_ERROR "The stock GameKit 2 Bluetooth profile requires size optimization and silent checks. Use a fresh PXA_FIRMWARE_BUILD_ROOT.")
    endif()
endfunction()

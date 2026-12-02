list(APPEND SDKCONFIG_DEFAULTS "${CMAKE_CURRENT_LIST_DIR}/compact.defaults")

function(pxa_bluetooth_check_compact_profile)
    if(NOT CONFIG_COMPILER_OPTIMIZATION_SIZE OR NOT CONFIG_COMPILER_OPTIMIZATION_ASSERTIONS_SILENT
       OR NOT CONFIG_COMPILER_OPTIMIZATION_CHECKS_SILENT)
        message(FATAL_ERROR "The compact Bluetooth profile requires size optimization and silent checks. Use a fresh PXA_FIRMWARE_BUILD_ROOT.")
    endif()
endfunction()

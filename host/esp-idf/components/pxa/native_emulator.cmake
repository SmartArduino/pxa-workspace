# SPDX-License-Identifier: Apache-2.0
get_filename_component(native_root
    "${CMAKE_CURRENT_LIST_DIR}/../../../../extensions/native-emulator" ABSOLUTE)
string(LENGTH "${CONFIG_PXA_NATIVE_EMULATOR_PUBLISHER}" native_signer_length)
if(NOT native_signer_length EQUAL 64 OR
   NOT CONFIG_PXA_NATIVE_EMULATOR_PUBLISHER MATCHES "^[a-f0-9]+$")
    message(FATAL_ERROR "Set PXA_NATIVE_EMULATOR_PUBLISHER to the signed probe publisher SHA-256")
endif()
idf_build_get_property(native_python PYTHON)
set(native_image "${CMAKE_CURRENT_BINARY_DIR}/peanut-gb.esp32-p4.pxn")
set(native_header "${CMAKE_CURRENT_BINARY_DIR}/native_approved.h")
set(native_app "${native_root}/apps/pxa-native-emulator-probe")
set(native_core "${native_app}/src/emulator_core.c")
add_custom_command(
    OUTPUT "${native_image}" "${native_header}"
    BYPRODUCTS "${CMAKE_CURRENT_BINARY_DIR}/peanut-gb.esp32-p4.elf"
    COMMAND "${native_python}" "${native_root}/tools/build_module.py"
        "${CMAKE_C_COMPILER}" "${native_image}" "${native_header}"
    DEPENDS "${native_core}"
        "${native_root}/src/module_memory.c"
        "${native_app}/include/pxa_native_emulator.h"
        "${native_app}/vendor/peanut-gb/peanut_gb.h"
        "${native_root}/tools/module.ld"
        "${native_root}/tools/build_module.py"
    VERBATIM)
target_sources(${COMPONENT_LIB} PRIVATE
    "${native_core}" "${native_header}" "src/runtime/pxa_esp_native_emulator.c")
target_include_directories(${COMPONENT_LIB} PRIVATE
    "${CMAKE_CURRENT_BINARY_DIR}" "${native_app}/include" "${native_app}/vendor/peanut-gb")
set_property(SOURCE "${native_core}" APPEND PROPERTY COMPILE_OPTIONS "-O2" "-fno-jump-tables")

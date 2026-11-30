# SPDX-License-Identifier: Apache-2.0
get_filename_component(gba_root "${CMAKE_CURRENT_LIST_DIR}/../../../extensions/native-emulator" ABSOLUTE)
string(LENGTH "${CONFIG_PXA_NATIVE_GBA_PUBLISHER}" gba_signer_length)
if(NOT gba_signer_length EQUAL 64 OR NOT CONFIG_PXA_NATIVE_GBA_PUBLISHER MATCHES "^[a-f0-9]+$")
    message(FATAL_ERROR "Set PXA_NATIVE_GBA_PUBLISHER to the native frontend publisher SHA-256")
endif()
idf_build_get_property(gba_python PYTHON)
set(gba_core "${gba_root}/src/gba_backend.c")
set(gba_vendor "${gba_root}/vendor/skyemu")
set(gba_dispatch "${CMAKE_CURRENT_BINARY_DIR}/gba_dispatch.inc")
add_custom_command(OUTPUT "${gba_dispatch}"
    COMMAND "${gba_python}" "${gba_root}/tools/gba_dispatch.py" "${gba_vendor}/arm7.h" "${gba_dispatch}"
    DEPENDS "${gba_root}/tools/gba_dispatch.py" "${gba_vendor}/arm7.h"
    VERBATIM)
if(NOT CONFIG_PXA_NATIVE_GBA_STATIC AND NOT CONFIG_PXA_NATIVE_GBA_DYNAMIC)
    message(FATAL_ERROR "Enable at least one native GBA backend")
endif()
target_sources(${COMPONENT_LIB} PRIVATE "src/runtime/pxa_esp_native_gba.c")
target_include_directories(${COMPONENT_LIB} PRIVATE "${gba_root}/include" "${gba_vendor}" "${CMAKE_CURRENT_BINARY_DIR}")
if(CONFIG_PXA_NATIVE_GBA_STATIC)
    target_sources(${COMPONENT_LIB} PRIVATE "${gba_core}" "${gba_dispatch}")
    set_property(SOURCE "${gba_core}" APPEND PROPERTY COMPILE_OPTIONS "-O3" "-fno-strict-aliasing" "-fsingle-precision-constant"
        "-Wno-unused-function" "-Wno-unused-variable" "-Wno-format" "-Wno-sign-compare"
        "-Wno-unused-parameter" "-Wno-missing-field-initializers" "-Wno-pointer-sign"
        "-Wno-missing-braces" "-Wno-char-subscripts")
endif()
if(CONFIG_PXA_NATIVE_GBA_DYNAMIC)
    set(gba_image "${CMAKE_CURRENT_BINARY_DIR}/gba.esp32-p4.pxn")
    set(gba_approved "${CMAKE_CURRENT_BINARY_DIR}/gba_approved.h")
    add_custom_command(OUTPUT "${gba_image}" "${gba_approved}"
        BYPRODUCTS "${CMAKE_CURRENT_BINARY_DIR}/gba.esp32-p4.elf"
        COMMAND "${gba_python}" "${gba_root}/tools/build_gba_module.py"
            "${CMAKE_C_COMPILER}" "${CMAKE_CURRENT_BINARY_DIR}" "${gba_image}" "${gba_approved}"
        DEPENDS "${gba_dispatch}" "${gba_core}" "${gba_vendor}/gba.h" "${gba_vendor}/gba_bios.h"
            "${gba_vendor}/sb_types.h" "${gba_root}/include/pxa_native_gba.h" "${gba_root}/tools/build_gba_module.py"
            "${gba_root}/tools/gba_module.ld" "${gba_root}/src/module_memory.c" "${gba_root}/src/gba_module_memory.c"
        VERBATIM)
    target_sources(${COMPONENT_LIB} PRIVATE "${gba_approved}")
endif()

# SPDX-License-Identifier: MIT
include_guard(GLOBAL)

# Add the existing product simulator host once, after the consumer has
# configured its libpxa and platform dependencies.
function(pxa_add_simulator_host)
    set(single_value
        APP_PAGES_TARGET FONT_TARGET LVGL_TARGET LVGL_SOURCE_DIR SDL2_TARGET CURL_TARGET
        BUILTINS_DIR INBOX_DIR STATE_DIR PUBLISHER_KEY)
    cmake_parse_arguments(PARSE_ARGV 0 ARG "" "${single_value}" "")
    if(ARG_UNPARSED_ARGUMENTS OR ARG_KEYWORDS_MISSING_VALUES)
        message(FATAL_ERROR "Invalid pxa_add_simulator_host arguments")
    endif()
    if(TARGET pxa::simulator_host OR TARGET pxa_simulator_host)
        message(FATAL_ERROR "pxa_add_simulator_host already registered pxa::simulator_host")
    endif()

    foreach(argument IN LISTS single_value)
        if(argument STREQUAL "PUBLISHER_KEY")
            continue()
        endif()
        if(ARG_${argument} STREQUAL "" OR NOT DEFINED ARG_${argument})
            message(FATAL_ERROR "pxa_add_simulator_host requires ${argument}")
        endif()
    endforeach()
    foreach(dependency IN ITEMS
            "${ARG_APP_PAGES_TARGET}" "${ARG_FONT_TARGET}" "${ARG_LVGL_TARGET}"
            "${ARG_SDL2_TARGET}" "${ARG_CURL_TARGET}"
            pxa::pxa pxa::adapters_posix pxa::adapters_openssl
            pxa::adapters_wamr pxa::adapters_lvgl)
        if(NOT TARGET "${dependency}")
            message(FATAL_ERROR "pxa_add_simulator_host requires CMake target ${dependency}")
        endif()
    endforeach()

    get_filename_component(lvgl_source "${ARG_LVGL_SOURCE_DIR}" ABSOLUTE)
    if(NOT EXISTS "${lvgl_source}/src/misc/cache/instance/lv_image_cache.h")
        message(FATAL_ERROR "LVGL_SOURCE_DIR must point to the LVGL 9.6 checkout used by LVGL_TARGET")
    endif()
    get_filename_component(sdk_root "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../.." ABSOLUTE)
    set(platform_headers "${sdk_root}/host/esp-idf/components/pxa/include")
    if(NOT EXISTS "${platform_headers}/pxa/pxa_surface_transform.h")
        message(FATAL_ERROR "The simulator SDK is missing host/esp-idf/components/pxa/include/pxa/pxa_surface_transform.h")
    endif()

    add_library(pxa_simulator_host STATIC
        "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/src/simulator_host.c")
    add_library(pxa::simulator_host ALIAS pxa_simulator_host)
    include("${sdk_root}/deps/pxa-system/cmake/PxaWamrMetadata.cmake")
    pxsys_apply_wamr_metadata(pxa_simulator_host)
    target_compile_features(pxa_simulator_host PRIVATE c_std_99)
    target_include_directories(pxa_simulator_host
        PUBLIC "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/include"
        PRIVATE "${lvgl_source}" "${platform_headers}")
    target_link_libraries(pxa_simulator_host
        PUBLIC pxa::pxa "${ARG_APP_PAGES_TARGET}" "${ARG_LVGL_TARGET}"
        PRIVATE pxa::adapters_posix pxa::adapters_openssl pxa::adapters_wamr
                pxa::adapters_lvgl "${ARG_FONT_TARGET}" "${ARG_SDL2_TARGET}"
                "${ARG_CURL_TARGET}")

    foreach(argument IN ITEMS BUILTINS_DIR INBOX_DIR STATE_DIR PUBLISHER_KEY)
        set(path "${ARG_${argument}}")
        if(path MATCHES "[;\r\n]")
            message(FATAL_ERROR "${argument} cannot contain a semicolon or newline")
        endif()
        string(REPLACE "\\" "\\\\" path "${path}")
        string(REPLACE "\"" "\\\"" path "${path}")
        if(argument STREQUAL "PUBLISHER_KEY")
            set(define PXA_SIMULATOR_PUBLISHER_KEY)
        else()
            string(REPLACE "_DIR" "" suffix "${argument}")
            set(define "PXA_SIMULATOR_PACKAGE_${suffix}")
        endif()
        target_compile_definitions(pxa_simulator_host PRIVATE "${define}=\"${path}\"")
    endforeach()
endfunction()

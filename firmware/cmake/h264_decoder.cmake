set(PXA_H264_DECODER "auto" CACHE STRING "H.264 decoder: auto, optimized or generic")
set_property(CACHE PXA_H264_DECODER PROPERTY STRINGS auto optimized generic)
set(PXA_ESP_OPENH264_DIR "" CACHE PATH "Path to the reviewed Espressif esp_openh264 component")

if(NOT PXA_H264_DECODER MATCHES "^(auto|optimized|generic)$")
    message(FATAL_ERROR "PXA_H264_DECODER must be auto, optimized or generic")
endif()

set(pxa_esp_openh264_dir "")
if(PXA_H264_DECODER STREQUAL "generic")
    return()
endif()
if(NOT PXA_BOARD_TARGET MATCHES "^(esp32p4|esp32s31)$")
    if(PXA_H264_DECODER STREQUAL "optimized")
        message(FATAL_ERROR "The optimized H.264 decoder supports ESP32-P4 and ESP32-S31 only")
    endif()
    return()
endif()

set(pxa_esp_openh264_dir "${PXA_ESP_OPENH264_DIR}")
if(NOT pxa_esp_openh264_dir)
    set(pxa_esp_openh264_dir "$ENV{PXA_ESP_OPENH264_DIR}")
endif()
if(NOT pxa_esp_openh264_dir)
    set(pxa_esp_openh264_dir "${CMAKE_CURRENT_LIST_DIR}/../../local/esp_openh264")
endif()
get_filename_component(pxa_esp_openh264_dir "${pxa_esp_openh264_dir}" REALPATH)
if(NOT EXISTS "${pxa_esp_openh264_dir}/CMakeLists.txt"
   OR NOT EXISTS "${pxa_esp_openh264_dir}/LICENSE"
   OR NOT EXISTS "${pxa_esp_openh264_dir}/include/esp_openh264_dec.h"
   OR NOT IS_DIRECTORY "${pxa_esp_openh264_dir}/libs/${PXA_BOARD_TARGET}")
    message(FATAL_ERROR "The reviewed esp_openh264 package for ${PXA_BOARD_TARGET} is missing or incomplete at "
        "${pxa_esp_openh264_dir}. Install it in local/esp_openh264, set PXA_ESP_OPENH264_DIR "
        "to its location, or select -DPXA_H264_DECODER=generic.")
endif()

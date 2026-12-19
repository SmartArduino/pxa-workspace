cmake_minimum_required(VERSION 3.16)

set(PXSYS_ROOT "${CMAKE_CURRENT_LIST_DIR}/../deps/pxa-system" CACHE PATH
    "Path to the imported pxa-system checkout")
set(PXA_BOARD "pai-touch" CACHE STRING "Selected board profile")

set(pxa_firmware "${CMAKE_CURRENT_LIST_DIR}")
add_compile_options(-Wno-missing-field-initializers)
include("${pxa_firmware}/cmake/board.cmake")
include("${pxa_firmware}/cmake/features.cmake")

# IDF generations can use different Kconfig defaults even for the same board.
if(NOT SDKCONFIG)
    set(SDKCONFIG "${CMAKE_BINARY_DIR}/sdkconfig")
endif()

# Board firmware and embedded PXA have independent release identities.
# Product integrations can supply PROJECT_VER without changing PXA_VERSION_STRING
# or the Host capability snapshot used for application compatibility.
if(NOT DEFINED PROJECT_VER)
    file(STRINGS "${CMAKE_CURRENT_LIST_DIR}/VERSION" PROJECT_VER LIMIT_COUNT 1)
    string(STRIP "${PROJECT_VER}" PROJECT_VER)
endif()
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_LIST_DIR}/VERSION" "${PXSYS_ROOT}/VERSION")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
include("${pxa_firmware}/cmake/board_properties.cmake")
project(pxa_esp_platform)
include("${pxa_firmware}/cmake/validation.cmake")
include("${pxa_firmware}/cmake/licensing.cmake")

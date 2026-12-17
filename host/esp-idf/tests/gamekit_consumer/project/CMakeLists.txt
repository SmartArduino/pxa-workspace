cmake_minimum_required(VERSION 3.20)
set(PROJECT_VER "gamekit-host-sdk-test")
include(cmake/pxa.cmake)
pxa_sdk_import(MODE EMBED MANAGER ON)
# The assembler supplies the reviewed components needed by this offline build.
list(APPEND EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/managed_components")
set(ENV{IDF_COMPONENT_MANAGER} "0")
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
pxa_sdk_configure()
idf_build_set_property(MINIMAL_BUILD ON)
project(pxa_gamekit_consumer)

# With the registry manager disabled, LVGL's manifest cannot add this edge.
idf_component_get_property(lvgl_library lvgl COMPONENT_LIB)
idf_component_get_property(freetype_library espressif__freetype COMPONENT_LIB)
target_link_libraries(${lvgl_library} PRIVATE ${freetype_library})

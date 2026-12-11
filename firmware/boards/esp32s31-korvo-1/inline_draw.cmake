# LVGL 9.6 ties its single-thread rasterizer to LV_OS_NONE. Korvo needs the
# FreeRTOS locks and uses only one software renderer on the LVGL task's core.
# Select upstream's inline branches in the SW dispatcher alone. Its headers
# and every other translation unit retain the FreeRTOS configuration and ABI.
idf_component_get_property(korvo_lvgl_dir lvgl__lvgl COMPONENT_DIR)
idf_component_get_property(korvo_lvgl_lib lvgl__lvgl COMPONENT_LIB)
set(korvo_sw_dir "${korvo_lvgl_dir}/src/draw/sw")
set(korvo_sw_input "${korvo_sw_dir}/lv_draw_sw.c")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${korvo_sw_input}")
file(SHA256 "${korvo_sw_input}" korvo_sw_hash)
if(NOT korvo_sw_hash STREQUAL "eaf1b070edc29c881ae4a4bc9242bd1a1cb0c14fc1d2128f57ec2b8810635eb6")
    message(WARNING "Unrecognized LVGL software renderer. Korvo will use the upstream draw worker.")
    return()
endif()

file(READ "${korvo_sw_input}" korvo_sw_source)
string(REPLACE "LV_USE_OS" "LV_OS_NONE" korvo_sw_source "${korvo_sw_source}")
# The OS-enabled private structure stores the current task in its worker slot.
string(REPLACE "draw_sw_unit->task_act" "draw_sw_unit->thread_dscs[0].task_act"
       korvo_sw_source "${korvo_sw_source}")
set(korvo_sw_output "${CMAKE_CURRENT_BINARY_DIR}/korvo-lvgl/lv_draw_sw.c")
file(CONFIGURE OUTPUT "${korvo_sw_output}" CONTENT "${korvo_sw_source}" @ONLY)
get_target_property(korvo_lvgl_sources ${korvo_lvgl_lib} SOURCES)
list(FILTER korvo_lvgl_sources EXCLUDE REGEX "(^|/)lv_draw_sw[.]c$")
list(APPEND korvo_lvgl_sources "${korvo_sw_output}")
set_property(TARGET ${korvo_lvgl_lib} PROPERTY SOURCES "${korvo_lvgl_sources}")
set_property(SOURCE "${korvo_sw_output}" TARGET_DIRECTORY ${korvo_lvgl_lib}
    APPEND PROPERTY INCLUDE_DIRECTORIES "${korvo_sw_dir}")
target_compile_definitions(${COMPONENT_LIB} PRIVATE PXA_KORVO_INLINE_DRAW_ACTIVE=1)

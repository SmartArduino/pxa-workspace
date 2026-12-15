# LVGL 9.6 ties inline software rendering to LV_OS_NONE. Select those
# branches only in the dispatcher so the rest of LVGL keeps its RTOS locks
# and the private draw structures keep their original ABI.
function(pxa_lvgl_enable_inline_draw active_define)
    if(NOT CONFIG_LV_OS_FREERTOS OR NOT CONFIG_LV_DRAW_SW_DRAW_UNIT_CNT EQUAL 1
       OR CONFIG_LV_USE_PARALLEL_DRAW_DEBUG)
        return()
    endif()
    idf_component_get_property(lvgl_dir lvgl__lvgl COMPONENT_DIR)
    idf_component_get_property(lvgl_lib lvgl__lvgl COMPONENT_LIB)
    set(sw_dir "${lvgl_dir}/src/draw/sw")
    set(sw_input "${sw_dir}/lv_draw_sw.c")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${sw_input}")
    file(SHA256 "${sw_input}" sw_hash)
    if(NOT sw_hash STREQUAL "eaf1b070edc29c881ae4a4bc9242bd1a1cb0c14fc1d2128f57ec2b8810635eb6")
        message(WARNING "Unrecognized LVGL software renderer. Using the upstream draw worker.")
        return()
    endif()

    file(READ "${sw_input}" sw_source)
    string(REPLACE "LV_USE_OS" "LV_OS_NONE" sw_source "${sw_source}")
    # The RTOS-enabled structure stores the active task in its worker slot.
    string(REPLACE "draw_sw_unit->task_act" "draw_sw_unit->thread_dscs[0].task_act"
           sw_source "${sw_source}")
    set(sw_output "${CMAKE_CURRENT_BINARY_DIR}/inline-lvgl/lv_draw_sw.c")
    file(CONFIGURE OUTPUT "${sw_output}" CONTENT "${sw_source}" @ONLY)
    get_target_property(lvgl_sources ${lvgl_lib} SOURCES)
    list(FILTER lvgl_sources EXCLUDE REGEX "(^|/)lv_draw_sw[.]c$")
    list(APPEND lvgl_sources "${sw_output}")
    set_property(TARGET ${lvgl_lib} PROPERTY SOURCES "${lvgl_sources}")
    set_property(SOURCE "${sw_output}" TARGET_DIRECTORY ${lvgl_lib}
        APPEND PROPERTY INCLUDE_DIRECTORIES "${sw_dir}")
    target_compile_definitions(${COMPONENT_LIB} PRIVATE ${active_define}=1)
endfunction()

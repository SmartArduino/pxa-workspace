# Include after project() in an isolated, test-only copy of the firmware project.
# Apply exactly the same observer to the baseline and the candidate.
if(NOT CONFIG_PXADB_TEST_CONTROL)
    message(FATAL_ERROR "Host measurements require PXADB test control")
endif()
function(pxa_host_probe_capacity component source)
    idf_component_get_property(lib "${component}" COMPONENT_LIB)
    idf_component_get_property(dir "${component}" COMPONENT_DIR)
    set_property(SOURCE "${dir}/${source}" TARGET_DIRECTORY ${lib} APPEND PROPERTY
        COMPILE_OPTIONS "-include${CMAKE_CURRENT_FUNCTION_LIST_DIR}/long_window.h")
endfunction()
pxa_host_probe_capacity(pxa src/services/pxa_esp_surface.c)
pxa_host_probe_capacity(pxadb src_pxa_service.cc)
idf_component_get_property(observer pxa_integration COMPONENT_LIB)
target_sources(${observer} PRIVATE "${CMAKE_CURRENT_LIST_DIR}/observer.c")
foreach(symbol pxa_esp_audio_render pxa_esp_surface_perf_stop pxsys_reference_lvgl_refresh_apps)
    target_link_options(${observer} INTERFACE "-Wl,--wrap=${symbol}")
endforeach()

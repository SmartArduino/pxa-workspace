# S31's API header does not promise restart after deinit. Enable full teardown
# only for the tested IDF controller wrapper and matching controller archives.
idf_build_get_property(bt_idf IDF_PATH)
set(bt_controller "${bt_idf}/components/bt/controller")
set(bt_libs "${bt_controller}/lib_esp32s31/esp32s31-bt-lib")
set(bt_restart_paths
    "${bt_controller}/esp32s31/bt.c"
    "${bt_libs}/libble_app.a"
    "${bt_libs}/libbredr_app.a"
    "${bt_libs}/libbtdm_common.a")
set(bt_restart_hashes
    f04ad1f711e06bfbe4f57fd9ae8ac83a9cc95572c7ade51aeb461c5cc0eec2ab
    e9f0b462e5deaca7da82d91d0cbeaca54d9b3f97e25b033a8597eca72a06ebc6
    08301519c231a02a797c47a69b3eacec2be2f31080581d688a2f749da4f42c80
    838d19fe086c016d18729255716274b2df6145d01fffec8f6de1648194e7f6d0)
set(bt_restart_supported TRUE)
foreach(bt_restart_path bt_restart_hash IN ZIP_LISTS bt_restart_paths bt_restart_hashes)
    if(NOT EXISTS "${bt_restart_path}")
        set(bt_restart_supported FALSE)
        break()
    endif()
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${bt_restart_path}")
    file(SHA256 "${bt_restart_path}" bt_restart_actual)
    if(NOT bt_restart_actual STREQUAL bt_restart_hash)
        set(bt_restart_supported FALSE)
        break()
    endif()
endforeach()
if(bt_restart_supported)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE PXA_BT_S31_CONTROLLER_RESTART=1)
endif()

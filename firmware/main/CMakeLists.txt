if(NOT DEFINED PXSYS_ROOT)
    get_filename_component(PXSYS_ROOT
        "${CMAKE_CURRENT_LIST_DIR}/../../deps/pxa-system" ABSOLUTE)
endif()

idf_build_get_property(pxa_board_component PXA_BOARD_COMPONENT)
idf_build_get_property(pxa_video_target IDF_TARGET)
idf_build_get_property(check_flash_read PXA_CHECK_FLASH_READ)

set(video_dependency "")
if(pxa_video_target MATCHES "^(esp32p4|esp32s31)$")
    set(video_dependency pxa_video_codecs)
endif()

if(check_flash_read)
    set(storage_probe_dependency app_update)
endif()

idf_component_register(SRCS "app_main.cc"
    INCLUDE_DIRS "."
    REQUIRES ${pxa_board_component} pxa_product pxadb
    PRIV_REQUIRES pxa_board_common nvs_flash ${video_dependency} ${storage_probe_dependency})
if(check_flash_read)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE PXA_CHECK_FLASH_READ=1)
endif()

idf_build_get_property(pxa_integration_board PXA_BOARD_ID)
if(pxa_integration_board STREQUAL "esp-mosaico")
    set(system_ui_bitmap_sources "system_ui_font.cc")
    set(system_ui_bitmap_assets "system_ui_glyphs.bin")
elseif(pxa_integration_board STREQUAL "espp4-a")
    set(system_ui_bitmap_sources "system_ui_font.cc")
    set(system_ui_bitmap_assets "system_ui_glyphs_p4.bin")
endif()

idf_component_register(SRCS "pxa_integration.cc" ${system_ui_bitmap_sources}
    EMBED_FILES ${system_ui_bitmap_assets}
    INCLUDE_DIRS "include"
    REQUIRES esp_app_format esp_timer joltwallet__littlefs lvgl nvs_flash pxa
             pxa_board_api pxa_system_esp pxa_system_reference_ui
             pxa_system_renderer_lvgl pxa_system_standard
             espressif__esp_lvgl_port pxadb 78__esp-wifi-connect
    PRIV_REQUIRES pxa_lvgl_input esp_hw_support esp_partition)

target_compile_definitions(${COMPONENT_LIB} PRIVATE PXA_DEVICE_BOARD_ID="${pxa_integration_board}")
if(system_ui_bitmap_sources)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE PXA_EMBED_SYSTEM_UI_BITMAP=1)
endif()
if(pxa_integration_board STREQUAL "espp4-a")
    target_compile_definitions(${COMPONENT_LIB} PRIVATE PXA_SYSTEM_UI_BITMAP_P4=1)
endif()

if(pxa_integration_board STREQUAL "pai-touch")
    target_compile_definitions(${COMPONENT_LIB} PRIVATE PXA_START_RUNTIME_BEFORE_PXADB=1)
endif()

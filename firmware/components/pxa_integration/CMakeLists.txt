idf_build_get_property(pxa_integration_board PXA_BOARD_ID)
idf_build_get_property(gamekit2_large_app PXA_GAMEKIT2_LARGE_APP)
if(pxa_integration_board STREQUAL "esp-mosaico")
    set(system_ui_bitmap_sources "system_ui_font.cc")
    set(system_ui_bitmap_assets "system_ui_glyphs.bin")
    set(launcher_thumbnail_bytes 196608)
elseif(pxa_integration_board MATCHES "^(espp4-a|doit-rt-pxa)$")
    set(system_ui_bitmap_sources "system_ui_font.cc")
    set(system_ui_bitmap_assets "system_ui_glyphs_p4.bin")
elseif(pxa_integration_board STREQUAL "esp32s31-korvo-1")
    set(system_ui_bitmap_sources "system_ui_font.cc")
    set(system_ui_bitmap_assets "system_ui_glyphs_korvo.bin")
elseif(pxa_integration_board STREQUAL "doit-gamekit-2" AND gamekit2_large_app)
    set(system_ui_bitmap_sources "system_ui_font.cc")
    set(system_ui_bitmap_assets "system_ui_glyphs_gamekit_2.bin")
    set(gamekit2_system_ui_bitmap ON)
endif()

idf_component_register(SRCS "pxa_integration.cc" "pxa_screenshot.cc" ${system_ui_bitmap_sources}
    EMBED_FILES ${system_ui_bitmap_assets}
    INCLUDE_DIRS "include"
    REQUIRES pxa_embed esp_app_format esp_timer joltwallet__littlefs lvgl nvs_flash pxa
             pxa_board_api pxa_system_esp pxa_system_reference_ui
             pxa_system_renderer_lvgl pxa_system_standard
             espressif__esp_lvgl_port pxadb pxa_wifi
    PRIV_REQUIRES pxa_board_common pxa_lvgl_input esp_hw_support esp_partition esp_rom)

target_compile_definitions(${COMPONENT_LIB} PRIVATE PXA_DEVICE_BOARD_ID="${pxa_integration_board}")
if(launcher_thumbnail_bytes)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE PXA_LAUNCHER_THUMBNAIL_BYTES=${launcher_thumbnail_bytes})
endif()

if(system_ui_bitmap_sources)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE PXA_EMBED_SYSTEM_UI_BITMAP=1)
endif()
if(pxa_integration_board MATCHES "^(espp4-a|doit-rt-pxa)$")
    target_compile_definitions(${COMPONENT_LIB} PRIVATE PXA_SYSTEM_UI_BITMAP_P4=1)
endif()
if(pxa_integration_board STREQUAL "esp32s31-korvo-1")
    target_compile_definitions(${COMPONENT_LIB} PRIVATE PXA_SYSTEM_UI_BITMAP_KORVO=1)
endif()
if(gamekit2_system_ui_bitmap)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE PXA_SYSTEM_UI_BITMAP_GAMEKIT2=1)
endif()

if(pxa_integration_board STREQUAL "pai-touch" OR pxa_integration_board STREQUAL "doit-esp32s31-devkit")
    target_compile_definitions(${COMPONENT_LIB} PRIVATE PXA_START_RUNTIME_BEFORE_PXADB=1)
endif()

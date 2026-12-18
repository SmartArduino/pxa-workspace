idf_build_get_property(product_id PXA_BOARD_ID)
idf_build_get_property(font PXA_SYSTEM_FONT)
idf_build_get_property(thumbnail_bytes PXA_THUMBNAIL_BYTES)
idf_build_get_property(runtime_first PXA_RUNTIME_BEFORE_PXADB)

set(sources "src/pxa_product.cc" "src/board_port.c" "src/pxa_screenshot.cc")
set(assets)
set(definitions PXA_DEVICE_BOARD_ID="${product_id}")
if(font)
    list(APPEND sources "src/system_ui_font.cc")
    list(APPEND definitions PXA_EMBED_SYSTEM_UI_BITMAP=1)
    if(font STREQUAL "default")
        list(APPEND assets "fonts/system_ui_glyphs.bin")
    elseif(font MATCHES "^(p4|korvo|gamekit_2)$")
        list(APPEND assets "fonts/system_ui_glyphs_${font}.bin")
        string(REPLACE "_" "" font_key "${font}")
        string(TOUPPER "${font_key}" font_key)
        list(APPEND definitions PXA_SYSTEM_UI_BITMAP_${font_key}=1)
    else()
        message(FATAL_ERROR "Unknown system font profile: ${font}")
    endif()
endif()
if(thumbnail_bytes)
    list(APPEND definitions PXA_LAUNCHER_THUMBNAIL_BYTES=${thumbnail_bytes})
endif()
if(runtime_first)
    list(APPEND definitions PXA_START_RUNTIME_BEFORE_PXADB=1)
endif()

idf_component_register(SRCS ${sources}
    EMBED_FILES ${assets}
    INCLUDE_DIRS "include"
    PRIV_INCLUDE_DIRS "fonts"
    REQUIRES pxa_embed pxa_port pxa_bluetooth pxa_system_clock pxa_system_core
             pxa_system_reference_ui pxa_system_standard lvgl
    PRIV_REQUIRES pxa pxa_system_esp pxa_system_renderer_lvgl pxa_lvgl_input
                  esp_app_format esp_timer joltwallet__littlefs nvs_flash log
                  espressif__esp_lvgl_port pxadb pxa_wifi esp_hw_support esp_partition esp_rom)
target_compile_definitions(${COMPONENT_LIB} PRIVATE ${definitions})

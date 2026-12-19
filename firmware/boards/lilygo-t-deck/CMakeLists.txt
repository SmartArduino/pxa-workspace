idf_component_register(
    SRCS "src/lilygo_t_deck_board.cc" "src/hardware.cc" "src/presenter.cc"
         "src/input.cc" "src/diagnostics.cc" "src/storage.cc"
         "src/lilygo_t_deck_audio.cc"
         "src/lilygo_t_deck_panel.cc" "src/lilygo_t_deck_touch.cc"
         "src/lilygo_t_deck_keyboard.cc" "src/lilygo_t_deck_trackball.cc"
         "src/lilygo_t_deck_backlight.cc" "src/lilygo_t_deck_battery.cc"
    INCLUDE_DIRS "include"
    PRIV_REQUIRES
        pxa_wifi esp_app_format esp_adc esp_driver_gpio esp_driver_spi esp_driver_sdspi
        esp_driver_i2s esp_driver_i2c esp_lcd esp_netif esp_rom esp_timer fatfs sdmmc
        esp_partition joltwallet__littlefs
        espressif__esp_lv_decoder espressif__esp_lvgl_port
        lvgl pxa pxadb pxa_product pxa_board_common pxa_system_reference_ui
        pxa_system_standard)

if(TARGET lvgl_docoder_lib)
    target_compile_definitions(lvgl_docoder_lib PRIVATE ESP_LV_ENABLE_HW_JPEG=0)
endif()

option(PXA_TDECK_INLINE_DRAW "Render single-worker LVGL scenes on its existing UI task" ON)
if(PXA_TDECK_INLINE_DRAW)
    include("${CMAKE_CURRENT_LIST_DIR}/../../cmake/lvgl_inline_draw.cmake")
    pxa_lvgl_enable_inline_draw(PXA_TDECK_INLINE_DRAW_ACTIVE)
endif()

if(CONFIG_LV_USE_FREETYPE)
    idf_component_get_property(lvgl_lib lvgl__lvgl COMPONENT_LIB)
    target_link_libraries(${lvgl_lib} PRIVATE idf::espressif__freetype)
    if(TARGET lvgl_docoder_lib)
        target_link_libraries(lvgl_docoder_lib PRIVATE idf::espressif__freetype)
    endif()
endif()

idf_component_register(SRCS "src/board.cc" "src/hardware.cc"
    PRIV_REQUIRES lvgl pxa_product pxa_board_common pxa espressif__esp_lvgl_port
                  esp_lcd esp_driver_gpio esp_driver_spi)

if(CONFIG_LV_USE_FREETYPE)
    idf_component_get_property(lvgl_lib lvgl__lvgl COMPONENT_LIB)
    target_link_libraries(${lvgl_lib} PRIVATE idf::espressif__freetype)
endif()
include("${CMAKE_CURRENT_LIST_DIR}/../../cmake/board_hardware.cmake")

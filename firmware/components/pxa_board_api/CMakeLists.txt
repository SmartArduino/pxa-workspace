idf_component_register(SRCS "pxa_board_api.c"
    INCLUDE_DIRS "include"
    REQUIRES pxa_port pxa_bluetooth esp_timer log lvgl nvs_flash pxa_system_clock pxa_system_core pxa_system_reference_ui pxa_system_standard)
target_include_directories(${COMPONENT_LIB} PRIVATE
    "${CMAKE_CURRENT_LIST_DIR}/../../../deps/pxa-system/libpxa/include")

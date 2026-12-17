idf_component_register(
    SRCS main.c display.cc panel/doit_gamekit_2_panel.cc
    PRIV_INCLUDE_DIRS panel
    PRIV_REQUIRES pxa_embed nvs_flash app_update esp_timer esp_lcd
                  esp_driver_gpio esp_driver_spi esp_driver_uart mbedtls
                  joltwallet__littlefs)
target_compile_features(${COMPONENT_LIB} PRIVATE cxx_std_20)
# The official panel uses designated initializers with zeroed trailing fields.
# Keep the board's configuration macros out of the SDK's compilation units.
set_source_files_properties("${CMAKE_CURRENT_SOURCE_DIR}/panel/doit_gamekit_2_panel.cc" PROPERTIES
    COMPILE_OPTIONS "-Wno-missing-field-initializers"
    COMPILE_DEFINITIONS "CONFIG_PXA_DOIT2_LCD_CLOCK_HZ=40000000;CONFIG_PXA_DOIT2_LCD_X_GAP=0;CONFIG_PXA_DOIT2_LCD_Y_GAP=0")

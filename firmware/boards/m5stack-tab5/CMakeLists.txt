idf_component_register(
    SRCS src/m5stack_tab5_board.cc src/m5stack_tab5_audio.cc src/m5stack_tab5_power.cc
        src/m5stack_tab5_panel.c src/m5stack_tab5_surface.cc src/m5stack_tab5_rotation.cc
        src/m5stack_tab5_sdio.cc src/m5stack_tab5_sd.cc src/m5stack_tab5_images.cc
    INCLUDE_DIRS include
    PRIV_INCLUDE_DIRS "${PXSYS_ROOT}/libpxa/adapters/include"
    PRIV_REQUIRES esp_app_format esp_driver_gpio esp_driver_i2c esp_driver_i2s pxa_render_accel
        esp_driver_jpeg esp_driver_ppa esp_driver_dma espressif__esp_new_jpeg
        esp_driver_ledc esp_driver_sdmmc esp_lcd esp_hw_support esp_timer
        esp_netif esp_wifi fatfs sdmmc espressif__esp_hosted
        pxa_wifi espressif__esp_lcd_touch_st7123
        espressif__esp_codec_dev espressif__esp_lv_decoder espressif__freetype
        pxa pxadb pxa_board_api pxa_board_common pxa_lvgl_memory
        pxa_system_standard pxa_system_reference_ui)

target_sources(${COMPONENT_LIB} PRIVATE src/m5stack_tab5_pixels.cc src/m5stack_tab5_pixels.S)
idf_component_get_property(tab5_video_host pxa COMPONENT_LIB)
set_property(SOURCE "${PXSYS_ROOT}/libpxa/src/services/video/video_service.c"
    TARGET_DIRECTORY ${tab5_video_host} APPEND PROPERTY COMPILE_DEFINITIONS
    PXA_VIDEO_COPY_PIXELS=m5stack_tab5_copy_frame PXA_VIDEO_COPY_ROWS=m5stack_tab5_copy_video_rows
    PXA_VIDEO_PACKED_SCALE=1)
set_property(SOURCE "${CMAKE_CURRENT_LIST_DIR}/../../components/pxa/src/services/pxa_esp_surface.c"
    TARGET_DIRECTORY ${tab5_video_host} APPEND PROPERTY COMPILE_DEFINITIONS
    PXA_SURFACE_COPY_PIXELS=m5stack_tab5_copy_frame)

option(PXA_TAB5_PIXEL_ACCEL "Use P4 v3 PIE RGB565 pixel primitives" ON)
option(PXA_TAB5_NATIVE_UI_DIRECT "Redraw only damaged native LVGL regions between guest frames" ON)
option(PXA_TAB5_SD_SINGLE_BLOCK "Diagnostic single-block TF transfers" OFF)
option(PXA_TAB5_LVGL_PPA_FILL "Use PPA for large opaque native LVGL fills" ON)
option(PXA_TAB5_LVGL_PPA_SELFTEST "Verify PPA pixels and cache guards at first native fill" OFF)
option(PXA_TAB5_PPA_FILL "Use PPA for cache-line-aligned bulk clears (benchmark first)" OFF)
target_compile_definitions(${COMPONENT_LIB} PRIVATE
    PXA_TAB5_PIXEL_ACCEL=$<BOOL:${PXA_TAB5_PIXEL_ACCEL}>
    PXA_TAB5_NATIVE_UI_DIRECT=$<BOOL:${PXA_TAB5_NATIVE_UI_DIRECT}>
    PXA_TAB5_SD_SINGLE_BLOCK=$<BOOL:${PXA_TAB5_SD_SINGLE_BLOCK}>
    PXA_TAB5_LVGL_PPA_FILL=$<BOOL:${PXA_TAB5_LVGL_PPA_FILL}>
    PXA_TAB5_LVGL_PPA_SELFTEST=$<BOOL:${PXA_TAB5_LVGL_PPA_SELFTEST}>
    PXA_TAB5_PPA_FILL=$<BOOL:${PXA_TAB5_PPA_FILL}>)
if(PXA_TAB5_PIXEL_ACCEL)
    idf_component_get_property(tab5_pixel_lvgl lvgl__lvgl COMPONENT_LIB)
    target_include_directories(${tab5_pixel_lvgl} PUBLIC "${CMAKE_CURRENT_LIST_DIR}/include")
    target_compile_definitions(${tab5_pixel_lvgl} PUBLIC
        LV_USE_DRAW_SW_ASM=255 LV_DRAW_SW_ASM_CUSTOM_INCLUDE="m5stack_tab5_pixels_lvgl.h")
    target_link_options(${COMPONENT_LIB} INTERFACE "-Wl,-u,m5stack_tab5_lvgl_fill")
    idf_component_get_property(tab5_pixel_core pxa COMPONENT_LIB)
    set_property(SOURCE "${PXSYS_ROOT}/libpxa/src/services/game_render/raster.c"
        "${PXSYS_ROOT}/libpxa/src/services/game_render/raster_rgb565.c"
        TARGET_DIRECTORY ${tab5_pixel_core} APPEND PROPERTY COMPILE_DEFINITIONS
        PXA_RASTER_FILL_RGB565=m5stack_tab5_fill_rgb565)
endif()

# The startup clock wrapper and the shared-controller guards for the TF card
# and the ESP32-C6 SDIO link are in the board sources.
target_link_options(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=xTaskCreatePinnedToCore")
foreach(sdio_operation read_bytes write_bytes read_blocks write_blocks read_byte write_byte)
    target_link_options(${COMPONENT_LIB} INTERFACE
        "-Wl,--wrap=sdmmc_io_${sdio_operation}"
        "-Wl,--undefined=__wrap_sdmmc_io_${sdio_operation}")
endforeach()
target_link_options(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=sdmmc_card_init" "-Wl,--undefined=__wrap_sdmmc_card_init")
foreach(sd_operation read_sectors write_sectors)
    target_link_options(${COMPONENT_LIB} INTERFACE
        "-Wl,--wrap=sdmmc_${sd_operation}"
        "-Wl,--undefined=__wrap_sdmmc_${sd_operation}")
endforeach()
idf_component_get_property(tab5_lvgl lvgl__lvgl COMPONENT_LIB)
target_link_libraries(${tab5_lvgl} PUBLIC idf::pxa_lvgl_memory PRIVATE idf::espressif__freetype)
if(TARGET lvgl_docoder_lib)
    target_compile_definitions(lvgl_docoder_lib PRIVATE ESP_LV_ENABLE_HW_JPEG=0)
    target_link_libraries(lvgl_docoder_lib PRIVATE idf::espressif__freetype)
endif()

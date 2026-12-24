idf_build_get_property(espp4_board_id PXA_BOARD_ID)
# A carrier selecting this component supplies espp4_pins.h and espp4_carrier.h
# through its own component. Only the development kit owns CSI and USB OTG.
if(espp4_board_id STREQUAL "espp4-a")
    set(espp4_carrier_sources src/carrier/camera.cc vendor/gc4023/gc4023.c
        src/carrier/usb.cc src/carrier/usb_restart.cc src/carrier/dsi_dma.c)
    set(espp4_carrier_includes src/carrier vendor/gc4023/include vendor/gc4023)
    set(espp4_carrier_requires esp_partition esp_driver_cam esp_driver_isp espressif__esp_cam_sensor
        espressif__esp_sccb_intf esp_hal_usb espressif__esp_tinyusb)
    set(espp4_carrier_linker LDFRAGMENTS src/carrier/camera.lf)
else()
    set(espp4_carrier_requires "${espp4_board_id}")
endif()

idf_component_register(
    ${espp4_carrier_linker}
    SRCS src/board.cc src/display.cc src/input.cc src/storage.cc src/diagnostics.cc
        src/audio.cc src/panel.c src/surface.cc src/rotation.cc
        src/sdio.cc src/sd.cc src/images.cc ${espp4_carrier_sources}
    INCLUDE_DIRS include
    PRIV_INCLUDE_DIRS ${espp4_carrier_includes}
        "${PXSYS_ROOT}/libpxa/adapters/include"
    PRIV_REQUIRES esp_app_format esp_driver_gpio esp_driver_i2c esp_driver_i2s pxa_render_accel
        esp_driver_jpeg esp_driver_ppa esp_driver_dma espressif__esp_h264 espressif__esp_new_jpeg
        esp_driver_ledc esp_driver_sdmmc esp_driver_uart esp_lcd esp_hw_support esp_timer
        esp_netif esp_wifi fatfs sdmmc p4_wireless ${espp4_carrier_requires}
        pxa_wifi espressif__esp_lcd_touch_st7123
        espressif__esp_codec_dev espressif__esp_lv_decoder espressif__freetype
        pxa pxadb pxa_product pxa_board_common pxa_lvgl_memory
        pxa_system_standard pxa_system_reference_ui)

# Keep the P4 assembly paired with its portable C++ fallback.
target_sources(${COMPONENT_LIB} PRIVATE src/pixels.cc src/pixels.S)
option(PXA_ESPP4_PIXEL_ACCEL "Use P4 v3 PIE RGB565 pixel primitives" ON)
option(PXA_ESPP4_NATIVE_UI_DIRECT "Redraw damaged native LVGL regions between guest frames" ON)
option(PXA_ESPP4_LVGL_PPA_FILL "Use PPA for large opaque native LVGL fills" ON)
option(PXA_ESPP4_LVGL_PPA_SELFTEST "Verify PPA pixels and cache guards at first native fill" OFF)
option(PXA_ESPP4_PPA_FILL "Use PPA for cache-line-aligned bulk clears (benchmark first)" OFF)
option(PXA_ESPP4_SD_SINGLE_BLOCK "Diagnostic single-block TF transfers" OFF)
foreach(flag PIXEL_ACCEL NATIVE_UI_DIRECT LVGL_PPA_FILL LVGL_PPA_SELFTEST PPA_FILL SD_SINGLE_BLOCK)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE
        PXA_ESPP4_${flag}=$<BOOL:${PXA_ESPP4_${flag}}>)
endforeach()

# Device probes must not contribute code or boot-time work to production.
function(espp4_device_test name source description)
    set(flag "PXA_ESPP4_${name}_SELFTEST")
    option(${flag} "${description}" OFF)
    if(${flag})
        target_sources(${COMPONENT_LIB} PRIVATE "tests/${source}_device_test.cc")
        target_compile_definitions(${COMPONENT_LIB} PRIVATE "${flag}=1")
    endif()
endfunction()
espp4_device_test(SD sd "Check TF throughput and integrity with a temporary file at boot")
espp4_device_test(PIXEL pixels "Run P4 pixel differential tests")
espp4_device_test(ROTATION rotation "Run the RGB565 rotation differential test")
espp4_device_test(AUDIO audio "Play a bounded tone and verify the ES8311 DAC reference at boot")

target_link_options(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=xTaskCreatePinnedToCore"
    "-Wl,--wrap=esp_h264_aligned_malloc" "-Wl,--wrap=esp_h264_aligned_calloc")
foreach(op io_read_bytes io_write_bytes io_read_blocks io_write_blocks io_read_byte io_write_byte
           card_init read_sectors write_sectors)
    target_link_options(${COMPONENT_LIB} INTERFACE
        "-Wl,--wrap=sdmmc_${op}" "-Wl,--undefined=__wrap_sdmmc_${op}")
endforeach()

idf_component_get_property(espp4_lvgl lvgl__lvgl COMPONENT_LIB)
target_link_libraries(${espp4_lvgl} PUBLIC idf::pxa_lvgl_memory PRIVATE idf::espressif__freetype)
if(TARGET lvgl_docoder_lib)
    target_compile_definitions(lvgl_docoder_lib PRIVATE ESP_LV_ENABLE_HW_JPEG=0)
    target_link_libraries(lvgl_docoder_lib PRIVATE idf::espressif__freetype)
endif()

if(PXA_ESPP4_PIXEL_ACCEL)
    target_include_directories(${espp4_lvgl} PUBLIC "${CMAKE_CURRENT_LIST_DIR}/include")
    target_compile_definitions(${espp4_lvgl} PUBLIC
        LV_USE_DRAW_SW_ASM=255 LV_DRAW_SW_ASM_CUSTOM_INCLUDE="espp4_a_pixels_lvgl.h")
    target_link_options(${COMPONENT_LIB} INTERFACE "-Wl,-u,espp4_a_lvgl_fill")
    idf_component_get_property(espp4_pixel_core pxa COMPONENT_LIB)
    set_property(SOURCE "${PXSYS_ROOT}/libpxa/src/services/game_render/raster.c"
        "${PXSYS_ROOT}/libpxa/src/services/game_render/raster_rgb565.c"
        TARGET_DIRECTORY ${espp4_pixel_core} APPEND PROPERTY COMPILE_DEFINITIONS
        PXA_RASTER_FILL_RGB565=espp4_a_fill_rgb565)
endif()

# DPI and CSI share IDF's private dw_gdma0 interrupt group. The board creates
# DPI on its pinned main task; camera driver setup must stay on that core.
if(espp4_board_id STREQUAL "espp4-a")
    target_link_options(${COMPONENT_LIB} INTERFACE
        "-Wl,--wrap=dw_gdma_new_channel" "-Wl,--undefined=__wrap_dw_gdma_new_channel"
        "-Wl,--wrap=esp_cpu_reset" "-Wl,--undefined=__wrap_esp_cpu_reset")
    option(PXA_ESPP4_MAPPED_STORAGE "Use mapped reads on the internal LittleFS volume" ON)
    if(PXA_ESPP4_MAPPED_STORAGE AND NOT CONFIG_LITTLEFS_MMAP_PARTITION)
        target_compile_definitions(${COMPONENT_LIB} PRIVATE PXA_ESPP4_MAPPED_STORAGE=1)
        target_link_options(${COMPONENT_LIB} INTERFACE
            "-Wl,--wrap=esp_partition_read" "-Wl,--undefined=__wrap_esp_partition_read")
    endif()
    idf_component_get_property(espp4_board_common pxa_board_common COMPONENT_LIB)
    target_compile_definitions(${espp4_board_common} PRIVATE PXA_BOARD_VISION_PIN_TO_INITIALIZING_CORE=1)

    # Diagnostic RAM/DMA proof only. Uses no CSI frame, filesystem or app image.
    option(PXA_ESPP4_CAMERA_DMA_IMAGE_SELFTEST "Compare synthetic PPA staging and Core image DMA before CSI start" OFF)
    if(PXA_ESPP4_CAMERA_DMA_IMAGE_SELFTEST)
        target_include_directories(${COMPONENT_LIB} PRIVATE tests)
        target_compile_definitions(${COMPONENT_LIB} PRIVATE PXA_ESPP4_CAMERA_DMA_IMAGE_SELFTEST=1)
    endif()
endif()

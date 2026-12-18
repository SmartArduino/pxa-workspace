# Component requirements are collected before sdkconfig is finalized. Keep
# this registration stable so enabling PXA cannot add sources without their
# include paths and linked components.
set(PXA_SRCS
    "src/runtime/pxa_host.c"
    "src/runtime/pxa_host_interaction.c"
    "src/runtime/pxa_host_activation_arena.c"
    "src/runtime/pxa_host_clock_slots.c"
    "src/runtime/pxa_host_pointer_mailbox.c"
    "src/runtime/pxa_esp_host.c"
    "src/runtime/pxa_esp_ime.c"
    "src/services/pxa_esp_audio.c"
    "src/services/pxa_esp_assets.c"
    "src/services/pxa_esp_resource_memory.c"
    "src/services/pxa_esp_system_font.c"
    "src/services/pxa_esp_font_source.c"
    "src/services/pxa_esp_net.c"
    "src/services/pxa_esp_wifi_transfer.c"
    "src/services/pxa_esp_services.c"
    "src/services/pxa_esp_storage_worker.c"
    "src/services/pxa_esp_fs_worker.c"
    "src/services/pxa_esp_sensor.c"
    "src/services/pxa_esp_haptics.c"
    "src/services/pxa_esp_video.c"
    "src/services/pxa_esp_fs_roots.c"
    "src/services/pxa_esp_volumes.c"
    "src/services/pxa_esp_image_blockdev.c"
    "src/services/pxa_esp_app_storage.c"
    "src/services/pxa_esp_private_copy.c"
    "src/services/pxa_esp_private_authority.c"
    "src/services/pxa_esp_surface.c"
    "src/package/pxa_development_trust.c"
    "src/package/pxa_package_disabled_policy.c"
    "src/package/pxa_esp_package_icon.c"
    "src/package/pxa_esp_package_policy.c"
    "src/package/pxa_esp_card_apps.c"
    "src/package/pxa_esp_card_home.c"
    "src/package/pxa_esp_package_store.c"
    "src/package/pxa_esp_transfer_receipt.c"
    "src/package/pxa_esp_app_transfer.c"
    "src/package/pxa_esp_legacy_adoption.c"
    "src/package/pxa_esp_resource_transfer.c"
    "src/package/pxa_esp_package_trust.c"
    "src/package/pxa_esp_container_stream.c"
    "src/package/pxa_esp_container_fetch.c"
    "src/package/pxa_esp_installations.c"
    "src/package/pxa_esp_publisher_directory.c"
    "src/package/pxa_esp_install_approval.c"
    "src/package/pxa_publisher_profile.c"
    "src/package/pxa_publisher_binding.c"
    "src/package/pxa_app_locators.c"
    "src/package/pxa_locator_migration.c"
    "src/package/pxa_esp_store_download.c"
    "src/package/pxa_esp_store_cache.c"
    "src/package/pxa_esp_record_seal.c"
    "src/package/pxa_esp_security.c"
    "src/ui/pxa_esp_ui_assets.c"
    "src/ui/pxa_esp_system_overlay.c"
    "src/ui/pxa_esp_directory_picker.c"
    "src/ui/pxa_esp_install_dialog.c"
    "src/ui/pxa_esp_card_dialog.c"
    "src/ui/pxa_esp_store_result.c")

# Product extension: absent from libpxa and the standard service inventory.
idf_build_get_property(PXA_VOICE_TRIGGER_ENABLED PXA_ENABLE_VOICE_TRIGGER)
get_filename_component(PXA_VOICE_TRIGGER_ROOT
    "${CMAKE_CURRENT_LIST_DIR}/../../../../extensions/voice-trigger" ABSOLUTE)
if(PXA_VOICE_TRIGGER_ENABLED)
    list(APPEND PXA_SRCS
        "${PXA_VOICE_TRIGGER_ROOT}/src/voice_trigger.c"
        "src/services/pxa_esp_voice_trigger.c")
endif()

# Native products can supply the existing audio sinks without linking the
# standalone mixer or its global codec allocation hooks.
idf_build_get_property(pxa_host_features PXA_HOST_FEATURES)
foreach(feature IN LISTS pxa_host_features)
    if(NOT feature MATCHES "^(ENCODED_AUDIO|BUFFERED_PCM|RASTER_IRAM|ALPHA_CANVAS_REFRESH|HTTP_REUSE|IME_SYSTEM_FONTS|OPTIMIZE_RASTER|OPTIMIZE_WAMR_CALLS|COMPACT_PACKAGE_CODE|LAUNCHER_CACHE|FACTORY_FONT_STAMP|RENDER_PGO|LARGE_PPA_FILL|COMPACT_PXADB)$")
        message(FATAL_ERROR "Unknown PXA Host feature: ${feature}")
    endif()
endforeach()
idf_build_get_property(PXA_BUILTIN_AUDIO_OUTPUT PXA_BUILTIN_AUDIO_OUTPUT)
if("${PXA_BUILTIN_AUDIO_OUTPUT}" STREQUAL "")
    set(PXA_BUILTIN_AUDIO_OUTPUT ON)
endif()
if(PXA_BUILTIN_AUDIO_OUTPUT)
    list(APPEND PXA_SRCS
        "src/services/pxa_audio_capture_input.cc"
        "src/services/pxa_audio_output.cc"
        "src/services/pxa_codec_memory.cc")
    if("ENCODED_AUDIO" IN_LIST pxa_host_features)
        list(APPEND PXA_SRCS "src/services/pxa_esp_encoded_audio.cc")
        set(PXA_HAS_ENCODED_AUDIO ON)
    endif()
endif()

idf_build_get_property(PXA_PERIPHERALS_ENABLED PXA_ENABLE_PERIPHERALS)
get_filename_component(PXA_PERIPHERALS_ROOT
    "${CMAKE_CURRENT_LIST_DIR}/../../../../extensions/peripherals" ABSOLUTE)
if(PXA_PERIPHERALS_ENABLED)
    list(APPEND PXA_SRCS "${PXA_PERIPHERALS_ROOT}/src/peripherals.c"
        "src/services/pxa_esp_peripherals.c")
endif()

list(APPEND PXA_SRCS "src/ui/pxa_esp_ui_shell.c")

if(NOT DEFINED PXSYS_ROOT)
    # Component requirements are collected in a separate CMake process where
    # root-project cache variables are intentionally unavailable.
    get_filename_component(PXSYS_ROOT
        "${CMAKE_CURRENT_LIST_DIR}/../../../../deps/pxa-system" ABSOLUTE)
endif()
if(NOT EXISTS "${PXSYS_ROOT}/libpxa")
    message(FATAL_ERROR "PXSYS_ROOT must point to the imported pxa-system")
endif()
set(PXA_C_CORE_ROOT "${PXSYS_ROOT}/libpxa")
include("${PXA_C_CORE_ROOT}/cmake/pxaSources.cmake")
set(PXA_ENABLE_PERMISSIONS "${CONFIG_PXA_ENABLE_PERMISSIONS}")
if(PXA_ENABLE_PERMISSIONS)
    list(APPEND PXA_SRCS "src/package/pxa_esp_permission_store.c")
else()
    list(APPEND PXA_SRCS "src/package/pxa_esp_permission_allow_all.c")
endif()
pxa_collect_sources(PXA_LIB_SOURCES "${PXA_C_CORE_ROOT}")
list(APPEND PXA_LIB_SOURCES "${PXA_C_CORE_ROOT}/adapters/network/pxa_lan_native.c")
list(APPEND PXA_SRCS
    ${PXA_LIB_SOURCES}
    "${PXA_C_CORE_ROOT}/adapters/esp/pxa_esp_mbedtls.c"
    "${PXA_C_CORE_ROOT}/adapters/esp/pxa_esp_posix_shim.c"
    "${PXA_C_CORE_ROOT}/adapters/posix/pxa_posix_fs.c"
    "${PXA_C_CORE_ROOT}/adapters/posix/pxa_scoped_fs.c"
    "${PXA_C_CORE_ROOT}/adapters/posix/pxa_file_browser.c"
    "${PXA_C_CORE_ROOT}/adapters/posix/pxa_import_destination.c"
    "${PXA_C_CORE_ROOT}/adapters/posix/pxa_posix_clock.c"
    "${PXA_C_CORE_ROOT}/adapters/posix/pxa_posix_scheduler_store.c"
    "${PXA_C_CORE_ROOT}/adapters/posix/pxa_posix_storage.c"
    "${PXA_C_CORE_ROOT}/adapters/posix/pxa_posix_installer.c"
    "${PXA_C_CORE_ROOT}/adapters/posix/pxa_posix_install_record.c"
    "${PXA_C_CORE_ROOT}/adapters/posix/pxa_posix_app_store.c"
    "${PXA_C_CORE_ROOT}/adapters/posix/pxa_posix_app_home.c"
    "${PXA_C_CORE_ROOT}/adapters/posix/pxa_posix_volume.c"
    "${PXA_C_CORE_ROOT}/adapters/posix/pxa_posix_ime.c"
    "${PXA_C_CORE_ROOT}/adapters/wamr/pxa_wamr_engine.c"
    "${PXA_C_CORE_ROOT}/adapters/wamr/pxa_wamr_file_reader.c"
    "${PXA_C_CORE_ROOT}/adapters/lvgl/pxa_lvgl_ui.c"
    "${PXA_C_CORE_ROOT}/adapters/lvgl/pxa_lvgl_file_picker.c"
    "${PXA_C_CORE_ROOT}/adapters/lvgl/pxa_lvgl_ui_symbols.c"
    "${PXA_C_CORE_ROOT}/adapters/lvgl/pxa_lvgl_image.c"
    "${PXA_C_CORE_ROOT}/adapters/lvgl/pxa_lvgl_gif.c"
    "${PXA_C_CORE_ROOT}/adapters/lvgl/pxa_lvgl_gif_native.c"
    "${PXA_C_CORE_ROOT}/adapters/esp/pxa_esp_rom_image.c"
    "${PXA_C_CORE_ROOT}/adapters/image/pxa_stream_png.c"
    "${PXA_C_CORE_ROOT}/adapters/image/vendor/pngle.c"
    "${PXA_C_CORE_ROOT}/adapters/image/vendor/miniz.c")
if(IDF_VERSION_MAJOR LESS 6)
    set(PXA_JSON_COMPONENT json)
else()
    set(PXA_JSON_COMPONENT espressif__cjson)
endif()
set(PXA_PRIV_REQUIRES
    bootloader_support
    ${PXA_JSON_COMPONENT}
    espressif__freetype
    mbedtls
    espressif__esp_audio_codec
    esp_http_client
    esp_wifi
    tcp_transport
    esp_netif
    esp_hw_support
    joltwallet__littlefs
    nvs_flash
    esp_psram
    fatfs
    esp_blockdev
    log
    pthread
    freertos)
list(APPEND PXA_PRIV_REQUIRES lz4 pxa_lvgl_ime)
set(PXA_REQUIRES lvgl esp_timer esp_mm pxa_render_accel pxa_port)
# CMake treats <CONFIG>_LOCATION as an imported target location property.
# Keep the public option name, but use a regular boolean build property.
idf_build_get_property(PXA_WIFI_LOCATION_ENABLED PXA_WIFI_LOCATION_ENABLED)
get_filename_component(PXA_WIFI_LOCATION_ROOT "${CMAKE_CURRENT_LIST_DIR}/../../../../extensions/wifi-location" ABSOLUTE)
if(PXA_WIFI_LOCATION_ENABLED)
    list(APPEND PXA_SRCS "${PXA_WIFI_LOCATION_ROOT}/src/wifi_location.c" "src/services/pxa_esp_wifi_location.cc")
    list(APPEND PXA_PRIV_REQUIRES pxa_wifi)
endif()
idf_build_get_property(PXA_TARGET IDF_TARGET)
if(PXA_TARGET STREQUAL "esp32s3" OR PXA_TARGET STREQUAL "esp32s31" OR PXA_TARGET STREQUAL "esp32p4")
    list(APPEND PXA_REQUIRES wamr)
endif()
set(PXA_RASTER_SPAN_IRAM_DEFAULT OFF)
if("RASTER_IRAM" IN_LIST pxa_host_features)
    set(PXA_RASTER_SPAN_IRAM_DEFAULT ON)
endif()
option(PXA_RASTER_SPAN_IRAM "Place GameRender raster hot functions in IRAM"
       ${PXA_RASTER_SPAN_IRAM_DEFAULT})
set(PXA_LINKER_FRAGMENTS)
set(PXA_RENDER_PGO "off" CACHE STRING "GameRender GCC profile: off, generate, use")
set_property(CACHE PXA_RENDER_PGO PROPERTY STRINGS off generate use)
if(PXA_RENDER_PGO STREQUAL "generate")
    list(APPEND PXA_LINKER_FRAGMENTS "render_pgo.lf")
endif()
if(PXA_RASTER_SPAN_IRAM AND CONFIG_COMPILER_OPTIMIZATION_PERF)
    if(CONFIG_IDF_TARGET_ESP32S31)
        list(APPEND PXA_LINKER_FRAGMENTS "raster_span.lf")
    elseif(CONFIG_IDF_TARGET_ESP32P4)
        list(APPEND PXA_LINKER_FRAGMENTS "raster_span_p4.lf")
    endif()
endif()

# The FS backend can also be built by headless Host tools/tests. Only the
# product binding enables the optional LVGL picker and advertises file-import.
set_property(SOURCE "src/services/pxa_esp_fs_roots.c" APPEND PROPERTY
    COMPILE_DEFINITIONS PXA_FS_IMPORT_LVGL=1)
idf_component_register(
    SRCS ${PXA_SRCS}
    INCLUDE_DIRS "${PXA_C_CORE_ROOT}/adapters/network" "include" "${PXA_C_CORE_ROOT}/include"
    PRIV_INCLUDE_DIRS "src/runtime"
                      "src/services"
                      "src/package"
                      "src/ui"
                      "${PXA_C_CORE_ROOT}/src"
                      "${PXA_C_CORE_ROOT}/adapters/include"
    REQUIRES ${PXA_REQUIRES}
    PRIV_REQUIRES ${PXA_PRIV_REQUIRES}
    LDFRAGMENTS ${PXA_LINKER_FRAGMENTS}
)
# Only the launcher cache changes declarations shared with the ESP bridge.
# Keep platform tuning on the exact translation units that consume it.
idf_build_get_property(copy_pixels PXA_COPY_PIXELS)
idf_build_get_property(copy_rows PXA_COPY_ROWS)
idf_build_get_property(net_priority PXA_NET_TASK_PRIORITY)
idf_build_get_property(zero_slice PXA_SURFACE_ZERO_SLICE_BYTES)
if(copy_pixels OR copy_rows)
    if(NOT copy_pixels MATCHES "^[a-zA-Z_][a-zA-Z_0-9]*$" OR
       NOT copy_rows MATCHES "^[a-zA-Z_][a-zA-Z_0-9]*$")
        message(FATAL_ERROR "Provide both PXA_BOARD_COPY_PIXELS and PXA_BOARD_COPY_ROWS functions")
    endif()
    set_property(SOURCE "${PXA_C_CORE_ROOT}/src/services/video/video_service.c"
        APPEND PROPERTY COMPILE_DEFINITIONS PXA_VIDEO_COPY_PIXELS=${copy_pixels}
        PXA_VIDEO_COPY_ROWS=${copy_rows} PXA_VIDEO_PACKED_SCALE=1)
    set_property(SOURCE "src/services/pxa_esp_surface.c"
        APPEND PROPERTY COMPILE_DEFINITIONS PXA_SURFACE_COPY_PIXELS=${copy_pixels})
endif()
if(net_priority)
    set_property(SOURCE "src/services/pxa_esp_net.c"
        APPEND PROPERTY COMPILE_DEFINITIONS PXA_ESP_NET_TASK_PRIORITY=${net_priority})
endif()
if(zero_slice)
    set_property(SOURCE "src/services/pxa_esp_surface.c"
        APPEND PROPERTY COMPILE_DEFINITIONS PXA_HOST_SURFACE_ZERO_SLICE_BYTES=${zero_slice})
endif()

if("LAUNCHER_CACHE" IN_LIST pxa_host_features)
    target_compile_definitions(${COMPONENT_LIB} PUBLIC PXA_LAUNCHER_CACHE=1)
endif()
if("FACTORY_FONT_STAMP" IN_LIST pxa_host_features)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE PXA_FACTORY_FONT_STAMP=1)
endif()
# The product opts into the guest adapter only when it supplies a radio.
idf_build_get_property(pxa_bluetooth_provider PXA_BLUETOOTH_PROVIDER)
if(pxa_bluetooth_provider AND CONFIG_PXA_ENABLE_PERMISSIONS)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE PXA_GUEST_BLUETOOTH=1)
else()
    target_compile_definitions(${COMPONENT_LIB} PRIVATE PXA_GUEST_BLUETOOTH=0)
endif()
if(CONFIG_PXA_NATIVE_EMULATOR_PROBE)
    include("${CMAKE_CURRENT_LIST_DIR}/native_emulator.cmake")
endif()
if(CONFIG_PXA_RENDER_ACCEL)
    set_property(SOURCE "${PXA_C_CORE_ROOT}/src/services/game_render/raster.c"
        "${PXA_C_CORE_ROOT}/src/services/game_render/raster_rgb565.c"
        APPEND PROPERTY COMPILE_DEFINITIONS
        PXA_RASTER_FILL_RGB565=pxa_render_fill_rgb565)
endif()
target_compile_definitions(${COMPONENT_LIB} PUBLIC
    PXA_ENABLE_LEGACY_CONTAINER=$<BOOL:${CONFIG_PXA_ENABLE_LEGACY_CONTAINER}>
    PXA_ENABLE_PERMISSIONS=$<BOOL:${CONFIG_PXA_ENABLE_PERMISSIONS}>)
if("HTTP_REUSE" IN_LIST pxa_host_features AND CONFIG_SPIRAM)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE PXA_ESP_HTTP_REUSE=1)
endif()
if("IME_SYSTEM_FONTS" IN_LIST pxa_host_features)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE PXA_IME_SYSTEM_UI_FONTS=1)
endif()
if(PXA_HAS_ENCODED_AUDIO OR "BUFFERED_PCM" IN_LIST pxa_host_features)
    # Encoded playback opens the buffered PCM provider, which requires 24 slots.
    target_compile_definitions(${COMPONENT_LIB} PUBLIC PXA_AUDIO_MIXER_PACKETS=24)
endif()
if("ALPHA_CANVAS_REFRESH" IN_LIST pxa_host_features)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE PXA_NATIVE_ALPHA_CANVAS_REFRESH=1)
endif()
if(PXA_HAS_ENCODED_AUDIO)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE PXA_HAS_ENCODED_AUDIO=1)
endif()
if(PXA_WIFI_LOCATION_ENABLED)
    target_include_directories(${COMPONENT_LIB} PUBLIC "${PXA_WIFI_LOCATION_ROOT}/include")
    target_compile_definitions(${COMPONENT_LIB} PUBLIC PXA_ENABLE_WIFI_LOCATION=1)
endif()
if(CONFIG_PXA_ENABLED AND CONFIG_LV_USE_FREETYPE)
    target_link_options(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=FT_Stream_Open")
    target_include_directories(freetype PRIVATE "${CMAKE_CURRENT_LIST_DIR}/src/ui")
    target_compile_definitions(freetype PRIVATE
        FT_CONFIG_OPTIONS_H="pxa_freetype_options.h")
endif()
if(PXA_VOICE_TRIGGER_ENABLED)
    target_include_directories(${COMPONENT_LIB} PUBLIC
        "${PXA_VOICE_TRIGGER_ROOT}/include")
    target_compile_definitions(${COMPONENT_LIB} PUBLIC PXA_ENABLE_VOICE_TRIGGER=1)
endif()
if(PXA_PERIPHERALS_ENABLED)
    target_include_directories(${COMPONENT_LIB} PUBLIC "${PXA_PERIPHERALS_ROOT}/include")
    target_compile_definitions(${COMPONENT_LIB} PUBLIC PXA_ENABLE_PERIPHERALS=1)
endif()
# Device benchmarks select O3 for the S31 span kernel and Watcher's native
# game renderer. Keep this local to the rasterizer and performance builds,
# without changing Guest/debug policy or unmeasured boards.
if(CONFIG_COMPILER_OPTIMIZATION_PERF AND
   (CONFIG_IDF_TARGET_ESP32S31 OR "OPTIMIZE_RASTER" IN_LIST pxa_host_features))
    set_property(SOURCE
        "${PXA_C_CORE_ROOT}/src/services/game_render/raster.c"
        "${PXA_C_CORE_ROOT}/src/services/game_render/raster_blit.c"
        "${PXA_C_CORE_ROOT}/src/services/game_render/raster_rgb565.c"
        APPEND PROPERTY COMPILE_OPTIONS "-O3")
endif()
if(NOT PXA_RENDER_PGO STREQUAL "off")
    include("${CMAKE_CURRENT_LIST_DIR}/render_pgo.cmake")
endif()
if(CONFIG_WAMR_ENABLE_LIBC_WASI)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE PXA_WAMR_LIBC_WASI=1)
endif()
include("${PXSYS_ROOT}/cmake/PxaWamrMetadata.cmake")
pxsys_apply_wamr_metadata(${COMPONENT_LIB})

# Explicit diagnostic build only: release builds incur no audio tracing cost.
if(PXA_AUDIO_LATENCY_TRACE)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE PXA_AUDIO_LATENCY_TRACE=1)
endif()
if(PXA_PRIORITY_TILE_TRACE)
    set_property(SOURCE "src/services/pxa_esp_surface.c"
        APPEND PROPERTY COMPILE_DEFINITIONS PXA_PRIORITY_TILE_TRACE=1)
endif()

if(CONFIG_IDF_TARGET_ESP32S3 OR CONFIG_IDF_TARGET_ESP32S31 OR CONFIG_IDF_TARGET_ESP32P4)
    include("${PXSYS_ROOT}/platforms/esp-idf/cmake/pxsys_wamr.cmake")
    pxsys_configure_wamr_esp_idf(__idf_wamr)
endif()

if("OPTIMIZE_WAMR_CALLS" IN_LIST pxa_host_features AND CONFIG_COMPILER_OPTIMIZATION_PERF)
    # ESP-IDF appends its -O2 after WAMR's release flags. Set the effective
    # level on the call path only, keeping the other runtime files at -O2.
    idf_component_get_property(PXA_WAMR_DIR wamr COMPONENT_DIR)
    set_property(SOURCE
        "${PXA_WAMR_DIR}/core/iwasm/aot/aot_runtime.c"
        "${PXA_WAMR_DIR}/core/iwasm/common/wasm_runtime_common.c"
        TARGET_DIRECTORY __idf_wamr APPEND PROPERTY COMPILE_OPTIONS "-O3")
    set_property(SOURCE "${PXA_C_CORE_ROOT}/adapters/wamr/pxa_wamr_engine.c"
        APPEND PROPERTY COMPILE_OPTIONS "-O3")
endif()

# Optional product-owned namespace issuer policy. This is firmware input, never
# an App or Store-supplied key. Export public authority data and review/pin it.
if(DEFINED PXA_NAMESPACE_ISSUERS_SOURCE AND NOT PXA_NAMESPACE_ISSUERS_SOURCE STREQUAL "")
    target_sources(${COMPONENT_LIB} PRIVATE "${PXA_NAMESPACE_ISSUERS_SOURCE}")
endif()

include("${CMAKE_CURRENT_LIST_DIR}/littlefs_usage.cmake")
cmake_language(EVAL CODE
    "cmake_language(DEFER DIRECTORY \"${CMAKE_SOURCE_DIR}\" CALL pxa_configure_littlefs_usage \"${CMAKE_CURRENT_LIST_DIR}\")")


# Keep size-constrained factory images within their existing partitions.
# Package installation and store metadata are outside the playback loop.
if("COMPACT_PACKAGE_CODE" IN_LIST pxa_host_features AND CONFIG_COMPILER_OPTIMIZATION_PERF)
    set_property(SOURCE
        "src/package/pxa_esp_package_store.c" "src/package/pxa_esp_store_download.c"
        "src/package/pxa_esp_installations.c" "src/package/pxa_esp_store_cache.c"
        APPEND PROPERTY COMPILE_OPTIONS "-Os")
endif()

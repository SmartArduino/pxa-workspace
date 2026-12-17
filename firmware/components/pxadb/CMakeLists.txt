if(CONFIG_PXADB_ENABLED AND (CONFIG_LIBC_NEWLIB_NANO_FORMAT OR CONFIG_NEWLIB_NANO_FORMAT))
    message(FATAL_ERROR "PXADB requires 64-bit printf support; disable nano printf to preserve timestamps and screenshot metadata.")
endif()

set(PXADB_PRIV_REQUIRES
    esp_app_format
    esp_driver_gpio
    esp_driver_uart
    esp_driver_usb_serial_jtag
    esp_hw_support
    esp_netif
    esp_new_jpeg
    esp_psram
    esp_system
    esp_timer
    freertos
    log
    joltwallet__littlefs
    mbedtls
    # IDF discovers dependencies before Kconfig has selected the LAN source.
    lwip
    protocomm
    pxa)

set(PXADB_SRCS "src_pxa_service.cc" "pxadb_transport.cc" "pxadb_jpeg_encode.cc")
if(CONFIG_PXADB_ENABLED AND CONFIG_PXADB_TEST_CONTROL AND CONFIG_IDF_TARGET_ESP32S31)
    list(APPEND PXADB_SRCS "pxadb_s31_counters.cc")
endif()
if(CONFIG_PXADB_LAN)
    list(APPEND PXADB_SRCS "pxadb_lan.cc")
endif()
if(CONFIG_PXADB_ENABLED AND (CONFIG_PXADB_TRANSPORT_UART OR CONFIG_PXADB_UART_SECONDARY))
    list(APPEND PXADB_SRCS "pxadb_uart_buffer.cc")
endif()
if(CONFIG_PXADB_JPEG_PSRAM_WORKSPACE)
    list(APPEND PXADB_SRCS "pxadb_jpeg_memory.cc")
endif()

idf_component_register(
    SRCS ${PXADB_SRCS}
    INCLUDE_DIRS "include"
    PRIV_REQUIRES ${PXADB_PRIV_REQUIRES})

if(PXA_RENDER_PGO STREQUAL "generate")
    target_sources(${COMPONENT_LIB} PRIVATE pxadb_pgo.cc)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE PXA_RENDER_PGO_GENERATE=1)
endif()

# Native debug filesystem maintenance reuses the SDK's bounded Host walker.
if(NOT DEFINED PXSYS_ROOT)
    get_filename_component(PXSYS_ROOT
        "${CMAKE_CURRENT_LIST_DIR}/../../../deps/pxa-system" ABSOLUTE)
endif()
target_include_directories(${COMPONENT_LIB} PRIVATE
    "${PXSYS_ROOT}/libpxa/adapters/include")

if(CONFIG_PXADB_ENABLED AND (CONFIG_PXADB_TRANSPORT_UART OR CONFIG_PXADB_UART_SECONDARY))
    target_link_libraries(${COMPONENT_LIB} INTERFACE
        "-Wl,--wrap=uart_driver_install")
endif()

if(CONFIG_PXADB_JPEG_PSRAM_WORKSPACE)
    target_link_libraries(${COMPONENT_LIB} INTERFACE
        "-Wl,--wrap=jpeg_calloc_inner"
        "-Wl,--wrap=jpeg_calloc_align_inner")
endif()

# Product main components resolve their board after dependencies have been
# registered. Read the final build property at generation time.
idf_build_get_property(PXADB_BOARD_ID PXA_BOARD_ID GENERATOR_EXPRESSION)
# Keep the diagnostic command server inside GameKit 2's 5 MiB application slot.
if(CONFIG_COMPILER_OPTIMIZATION_PERF)
    set_property(SOURCE src_pxa_service.cc APPEND PROPERTY COMPILE_OPTIONS
        "$<$<STREQUAL:${PXADB_BOARD_ID},doit-gamekit-2>:-Os>")
endif()
target_compile_definitions(${COMPONENT_LIB} PRIVATE
    PXA_FIRMWARE_BOARD="${PXADB_BOARD_ID}")

if(CONFIG_PXADB_TRANSPORT_USB_CDC)
    target_link_libraries(${COMPONENT_LIB} PRIVATE idf::espressif__esp_tinyusb)
endif()

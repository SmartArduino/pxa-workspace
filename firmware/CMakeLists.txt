cmake_minimum_required(VERSION 3.16)

set(PXSYS_ROOT "${CMAKE_CURRENT_LIST_DIR}/../deps/pxa-system" CACHE PATH
    "Path to the imported pxa-system checkout")
set(PXA_BOARD "pai-touch" CACHE STRING "Selected board profile")
set(PXA_WIFI_LOCATION_DEFAULT OFF)
if(PXA_BOARD STREQUAL "pai-touch" OR PXA_BOARD STREQUAL "doit-gamekit-2")
    set(PXA_WIFI_LOCATION_DEFAULT ON)
endif()
option(PXA_ENABLE_WIFI_LOCATION "Expose permission-controlled Wi-Fi positioning snapshots" ${PXA_WIFI_LOCATION_DEFAULT})

if(NOT EXISTS "${PXSYS_ROOT}/CMakeLists.txt")
    message(FATAL_ERROR "PXSYS_ROOT must contain an initialized pxa-system checkout")
endif()
if(NOT EXISTS "${CMAKE_CURRENT_LIST_DIR}/boards/${PXA_BOARD}/CMakeLists.txt")
    message(FATAL_ERROR "Unknown PXA_BOARD: ${PXA_BOARD}")
endif()
if(NOT EXISTS "${CMAKE_CURRENT_LIST_DIR}/boards/${PXA_BOARD}/board.cmake")
    message(FATAL_ERROR "Board ${PXA_BOARD} must provide board.cmake metadata")
endif()
include("${CMAKE_CURRENT_LIST_DIR}/boards/${PXA_BOARD}/board.cmake")
if(PXA_BOARD_MAINTENANCE_STATUS STREQUAL "retired")
    message(WARNING "Board ${PXA_BOARD} is no longer maintained or released. Maintained hardware profile: ${PXA_BOARD_SUCCESSOR}. Profiles are not interchangeable between hardware revisions.")
endif()
if(NOT DEFINED PXA_BOARD_TARGET)
    message(FATAL_ERROR "Board ${PXA_BOARD} must set PXA_BOARD_TARGET")
endif()
if(NOT DEFINED PXA_BOARD_COMPONENT)
    message(FATAL_ERROR "Board ${PXA_BOARD} must set PXA_BOARD_COMPONENT")
endif()

# The target must be known before ESP-IDF starts component discovery. Board
# builds have independent build directories, so the board is authoritative.
set(IDF_TARGET "${PXA_BOARD_TARGET}" CACHE STRING "ESP-IDF target" FORCE)

add_compile_options(-Wno-missing-field-initializers)

include("${PXSYS_ROOT}/cmake/PxaWamrSource.cmake")
set(pxa_wamr_source "${CMAKE_BINARY_DIR}/pxa-wamr-source/wamr")
pxa_prepare_wamr_source("${PXSYS_ROOT}/wamr" "${pxa_wamr_source}" esp-idf)
# Board components are selected before ESP-IDF discovers components.  This is
# intentionally a CMake choice rather than a global CONFIG_BOARD_TYPE choice.
list(APPEND EXTRA_COMPONENT_DIRS
    "${CMAKE_CURRENT_LIST_DIR}/boards/${PXA_BOARD}"
    "${pxa_wamr_source}")

set(SDKCONFIG_DEFAULTS
    "${CMAKE_CURRENT_LIST_DIR}/sdkconfig.defaults"
    ${PXA_BOARD_SDKCONFIG_BASE}
    "${CMAKE_CURRENT_LIST_DIR}/boards/${PXA_BOARD}/sdkconfig.defaults")

include("${CMAKE_CURRENT_LIST_DIR}/cmake/bluetooth/profile.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/cmake/h264_decoder.cmake")
if(pxa_esp_openh264_dir)
    list(APPEND EXTRA_COMPONENT_DIRS "${pxa_esp_openh264_dir}")
    list(APPEND SDKCONFIG_DEFAULTS
        "${CMAKE_CURRENT_LIST_DIR}/components/pxa_video_codecs/sdkconfig.esp_openh264.defaults")
    set(board_codec_defaults
        "${CMAKE_CURRENT_LIST_DIR}/boards/${PXA_BOARD}/sdkconfig.esp_openh264.defaults")
    if(EXISTS "${board_codec_defaults}")
        list(APPEND SDKCONFIG_DEFAULTS "${board_codec_defaults}")
    endif()
endif()

# Apply the flash layout profile after codec defaults, which may select -O2.
if(PXA_BOARD STREQUAL "doit-gamekit-2")
    include("${CMAKE_CURRENT_LIST_DIR}/boards/doit-gamekit-2/build_profile.cmake")
elseif(PXA_BOARD STREQUAL "esp-mosaico" AND PXA_BLUETOOTH_DISCOVERY STREQUAL "ON")
    include("${CMAKE_CURRENT_LIST_DIR}/cmake/bluetooth/compact.cmake")
    list(APPEND SDKCONFIG_DEFAULTS "${CMAKE_CURRENT_LIST_DIR}/boards/esp-mosaico/sdkconfig.bluetooth.defaults")
endif()

# Keep the generated Kconfig state per board. The shared firmware/sdkconfig
# would otherwise leak flash size, partition table and feature choices from a
# previously built board into the next one.
if(NOT SDKCONFIG)
    set(SDKCONFIG "${CMAKE_CURRENT_LIST_DIR}/sdkconfig.${PXA_BOARD}")
endif()

# Board firmware and embedded PXA have independent release identities.
# Product integrations can supply PROJECT_VER without changing PXA_VERSION_STRING
# or the Host capability snapshot used for application compatibility.
if(NOT DEFINED PROJECT_VER)
    file(STRINGS "${CMAKE_CURRENT_LIST_DIR}/VERSION" PROJECT_VER LIMIT_COUNT 1)
    string(STRIP "${PROJECT_VER}" PROJECT_VER)
endif()
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_LIST_DIR}/VERSION" "${PXSYS_ROOT}/VERSION")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)
if(PXA_BOARD_BOOTLOADER_COMPONENT_DIRS)
    idf_build_set_property(BOOTLOADER_EXTRA_COMPONENT_DIRS
        "${PXA_BOARD_BOOTLOADER_COMPONENT_DIRS}" APPEND)
endif()
# Each board can resolve a different managed-component graph. Keep its exact
# resolution in a separate lock file instead of rewriting another board's.
idf_build_set_property(DEPENDENCIES_LOCK "dependencies.lock.${PXA_BOARD}")
# Component CMakeLists files are expanded in a separate CMake process. Publish
# the selected board component through an ESP-IDF build property instead of
# relying on the top-level PXA_BOARD cache variable in that process.
idf_build_set_property(PXA_BOARD_COMPONENT "${PXA_BOARD_COMPONENT}")
idf_build_set_property(PXA_BOARD_ID "${PXA_BOARD}")
idf_build_set_property(PXA_GAMEKIT2_LARGE_APP "${PXA_GAMEKIT2_LARGE_APP}")
if(pxa_esp_openh264_dir)
    idf_build_set_property(PXA_USE_ESP_OPENH264 ON)
    set(pxa_binary_audit_args --esp-openh264-root "${pxa_esp_openh264_dir}")
else()
    idf_build_set_property(PXA_USE_ESP_OPENH264 OFF)
endif()
idf_build_set_property(PXA_ENABLE_VOICE_TRIGGER "${PXA_ENABLE_VOICE_TRIGGER}")
idf_build_set_property(PXA_ENABLE_PERIPHERALS "${PXA_BOARD_ENABLE_PERIPHERALS}")
idf_build_set_property(PXA_WIFI_LOCATION_ENABLED "${PXA_ENABLE_WIFI_LOCATION}")
idf_build_set_property(MINIMAL_BUILD ON)
# The generic ESP PXA host has no app_pages dependency. Legacy products can
# provide their own compatibility component without changing this project.
idf_build_set_property(PXA_ENABLE_APP_PAGES_COMPAT OFF)

project(pxa_esp_platform)
if(PXA_BOARD STREQUAL "doit-gamekit-2")
    pxa_gamekit2_check_build_profile()
endif()
if(COMMAND pxa_bluetooth_check_compact_profile)
    pxa_bluetooth_check_compact_profile()
endif()
if(PXA_BLUETOOTH_DISCOVERY STREQUAL "ON" AND (NOT CONFIG_BT_ENABLED
   OR (PXA_BOARD_COMPONENT STREQUAL "espp4-a" AND
       (NOT CONFIG_P4_WIRELESS OR NOT CONFIG_BT_CONTROLLER_DISABLED OR NOT CONFIG_BT_NIMBLE_ENABLED
        OR NOT CONFIG_BT_NIMBLE_ROLE_OBSERVER OR CONFIG_BT_NIMBLE_TRANSPORT_UART
        OR NOT CONFIG_BT_NIMBLE_ROLE_CENTRAL OR NOT CONFIG_BT_NIMBLE_GATT_CLIENT
        OR NOT CONFIG_BT_NIMBLE_SECURITY_ENABLE OR CONFIG_BT_NIMBLE_ROLE_PERIPHERAL
        OR CONFIG_BT_NIMBLE_ROLE_BROADCASTER))
   OR (PXA_BOARD_TARGET STREQUAL "esp32s3" AND
       (NOT CONFIG_BT_NIMBLE_ENABLED OR NOT CONFIG_BT_NIMBLE_ROLE_OBSERVER
        OR NOT CONFIG_BT_NIMBLE_ROLE_CENTRAL OR NOT CONFIG_BT_NIMBLE_GATT_CLIENT
        OR NOT CONFIG_BT_NIMBLE_SECURITY_ENABLE))
   OR (PXA_BOARD_TARGET STREQUAL "esp32s31" AND
       (NOT CONFIG_BT_BLUEDROID_ENABLED OR NOT CONFIG_BTDM_CTRL_MODE_BTDM
        OR NOT CONFIG_BT_CLASSIC_ENABLED OR NOT CONFIG_BT_BLE_42_SCAN_EN
        OR NOT CONFIG_BT_GATTC_ENABLE OR NOT CONFIG_BT_BLE_42_ADV_EN OR NOT CONFIG_BT_BLE_SMP_ENABLE))))
    message(FATAL_ERROR "Existing sdkconfig overrides the Bluetooth profile. Use a fresh PXA_FIRMWARE_BUILD_ROOT for the Bluetooth build.")
endif()
# A persisted sdkconfig keeps the larger startup DMA reserve it was generated
# with. The ESPP4-A Bluetooth profile lowers it so NimBLE has internal SRAM
# left; a stale value makes PSRAM startup abort with ESP_ERR_NO_MEM before
# app_main. Reject that image instead of producing one that panics on boot.
if(PXA_BLUETOOTH_DISCOVERY STREQUAL "ON" AND PXA_BOARD_COMPONENT STREQUAL "espp4-a")
    file(STRINGS "${CMAKE_CURRENT_LIST_DIR}/cmake/bluetooth/esp32p4.defaults"
        pxa_bt_p4_reserve_line REGEX "^CONFIG_SPIRAM_MALLOC_RESERVE_INTERNAL=")
    string(REGEX REPLACE "^CONFIG_SPIRAM_MALLOC_RESERVE_INTERNAL=" ""
        pxa_bt_p4_reserve "${pxa_bt_p4_reserve_line}")
    if(NOT pxa_bt_p4_reserve MATCHES "^[0-9]+$")
        message(FATAL_ERROR "Missing SPIRAM_MALLOC_RESERVE_INTERNAL in cmake/bluetooth/esp32p4.defaults")
    endif()
    if(CONFIG_SPIRAM_MALLOC_RESERVE_INTERNAL GREATER pxa_bt_p4_reserve)
        message(FATAL_ERROR
            "Existing sdkconfig reserves ${CONFIG_SPIRAM_MALLOC_RESERVE_INTERNAL} bytes of internal DMA RAM, "
            "but the ESPP4-A Bluetooth profile allows ${pxa_bt_p4_reserve}. "
            "Delete firmware/sdkconfig.espp4-a or use a fresh PXA_FIRMWARE_BUILD_ROOT for the Bluetooth build.")
    endif()
endif()
if(PXA_BLUETOOTH_DISCOVERY STREQUAL "OFF" AND CONFIG_BT_ENABLED AND
   (PXA_BOARD_TARGET MATCHES "^(esp32s3|esp32s31)$" OR PXA_BOARD_COMPONENT STREQUAL "espp4-a"))
    message(FATAL_ERROR "Existing sdkconfig still enables Bluetooth. Use a fresh PXA_FIRMWARE_BUILD_ROOT for a build without Bluetooth.")
endif()
if(pxa_esp_openh264_dir AND NOT CONFIG_ESP32P4_SELECTS_REV_LESS_V3)
    message(STATUS "PXA H.264 decoder: optimized esp_openh264 (${pxa_esp_openh264_dir})")
elseif(PXA_BOARD_TARGET MATCHES "^(esp32p4|esp32s31)$")
    message(STATUS "PXA H.264 decoder: generic OpenH264")
endif()
if(TARGET __idf_esp_driver_i2c)
    include("${CMAKE_CURRENT_LIST_DIR}/cmake/i2c_sync_probe.cmake")
endif()
if(CONFIG_PXA_ENABLED AND TARGET __idf_esp_http_client)
    include("${CMAKE_CURRENT_LIST_DIR}/cmake/http_stream_logging.cmake")
endif()
if(CONFIG_PXA_ENABLED AND CONFIG_FATFS_USE_FASTSEEK AND TARGET __idf_fatfs)
    include("${CMAKE_CURRENT_LIST_DIR}/cmake/fatfs_fragmented_reads.cmake")
endif()

include("${PXSYS_ROOT}/cmake/PxaLicensePolicy.cmake")
if(CONFIG_LV_USE_FS_FROGFS OR CONFIG_LV_USE_THORVG)
    message(FATAL_ERROR "PXA system license policy prohibits bundled FrogFS/ThorVG implementations")
endif()
if(TARGET __idf_lvgl__lvgl)
    pxa_restrict_lvgl(__idf_lvgl__lvgl)
endif()


if(CONFIG_PXA_ENABLED)
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    # On a fresh ESP-IDF build compile_commands also names generated sources.
    # Scan maintained source before compilation; the post-link gate below scans
    # every compiled source and header once their generators have completed.
    add_custom_target(pxa_system_license_gate
        COMMAND "${Python3_EXECUTABLE}"
            "${PXSYS_ROOT}/tools/licensing/check_system_licenses.py"
            --source-root "${PXSYS_ROOT}/libpxa"
            --source-root "${PXSYS_ROOT}/system"
            --source-root "${PXSYS_ROOT}/ui"
            --source-root "${PXSYS_ROOT}/platforms"
        COMMENT "Checking system source license policy"
        VERBATIM)
    add_dependencies(__idf_pxa pxa_system_license_gate)
    idf_build_get_property(pxa_python PYTHON)
    idf_build_get_property(pxa_elf EXECUTABLE)
    get_filename_component(pxa_compiler_bin "${CMAKE_C_COMPILER}" DIRECTORY)
    get_filename_component(pxa_toolchain_root "${pxa_compiler_bin}/.." ABSOLUTE)
    add_custom_command(TARGET ${pxa_elf} POST_BUILD
        COMMAND "${pxa_python}" "${PXSYS_ROOT}/tools/licensing/check_system_licenses.py"
            --compile-commands "${CMAKE_BINARY_DIR}/compile_commands.json"
            --ninja-dependencies --toolchain-root "${pxa_toolchain_root}"
        COMMENT "Checking compiled headers and runtime license exceptions"
        VERBATIM)

    add_custom_command(TARGET ${pxa_elf} POST_BUILD
        COMMAND "${pxa_python}" "${CMAKE_CURRENT_LIST_DIR}/../tools/audit-system-binaries.py"
            --map "${CMAKE_BINARY_DIR}/${CMAKE_PROJECT_NAME}.map"
            --idf-root "$ENV{IDF_PATH}"
            --firmware-root "${CMAKE_CURRENT_LIST_DIR}"
            --compiler "${CMAKE_C_COMPILER}"
            ${pxa_binary_audit_args}
        COMMENT "Checking linked prebuilt system licenses"
        VERBATIM)
    set_property(TARGET ${pxa_elf} APPEND PROPERTY LINK_DEPENDS
        "${CMAKE_CURRENT_LIST_DIR}/../tools/audit-system-binaries.py"
        "${CMAKE_CURRENT_LIST_DIR}/../tools/system-binary-licenses.json")
    if(pxa_esp_openh264_dir)
        set_property(TARGET ${pxa_elf} APPEND PROPERTY LINK_DEPENDS "${pxa_esp_openh264_dir}/LICENSE")
    endif()

    add_custom_command(TARGET ${pxa_elf} POST_BUILD
        COMMAND "${pxa_python}" "${CMAKE_CURRENT_LIST_DIR}/../tools/audit-codec-memory.py"
            --elf "$<TARGET_FILE:${pxa_elf}>"
            --map "${CMAKE_BINARY_DIR}/${CMAKE_PROJECT_NAME}.map"
            --codec-dir "${CMAKE_CURRENT_LIST_DIR}/managed_components/espressif__esp_audio_codec/lib/${IDF_TARGET}"
            --readelf "${CMAKE_READELF}"
            --report "${CMAKE_BINARY_DIR}/codec-memory-audit.json"
        COMMENT "Checking codec allocations use the shared resource budget"
        VERBATIM)
    set_property(TARGET ${pxa_elf} APPEND PROPERTY LINK_DEPENDS
        "${CMAKE_CURRENT_LIST_DIR}/../tools/audit-codec-memory.py")
endif()

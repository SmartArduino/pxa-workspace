if(PXA_BOARD_BOOTLOADER_COMPONENT_DIRS)
    idf_build_set_property(BOOTLOADER_EXTRA_COMPONENT_DIRS
        "${PXA_BOARD_BOOTLOADER_COMPONENT_DIRS}" APPEND)
endif()
# Component Manager includes the active IDF in the dependency graph.
# A board can switch IDF series without replacing the other series' lock.
set(pxa_idf_series "${IDF_VERSION_MAJOR}.${IDF_VERSION_MINOR}")
idf_build_set_property(DEPENDENCIES_LOCK "boards/${PXA_BOARD}/idf-${pxa_idf_series}.lock")
# Component CMakeLists files are expanded in a separate CMake process. Publish
# the selected board component through an ESP-IDF build property instead of
# relying on the top-level PXA_BOARD cache variable in that process.
idf_build_set_property(PXA_BOARD_COMPONENT "${PXA_BOARD_COMPONENT}")
idf_build_set_property(PXA_BOARD_ID "${PXA_BOARD}")
foreach(option IN ITEMS SYSTEM_FONT THUMBNAIL_BYTES RUNTIME_BEFORE_PXADB BT_NAME BT_P4_WIRELESS
                        COPY_PIXELS COPY_ROWS NET_TASK_PRIORITY SURFACE_ZERO_SLICE_BYTES
                        CHECK_FLASH_READ)
    idf_build_set_property(PXA_${option} "${PXA_BOARD_${option}}")
endforeach()
idf_build_set_property(PXA_HOST_FEATURES "${PXA_BOARD_HOST_FEATURES}")
foreach(option IN LISTS PXA_BOARD_BUILD_OPTIONS)
    idf_build_set_property(${option} "${${option}}")
endforeach()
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

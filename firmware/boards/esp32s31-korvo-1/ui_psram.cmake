idf_component_get_property(korvo_system esp_system COMPONENT_LIB)
# IDF's shared-bus scanner normally expects both mapped segments in
# PSRAM. In this layout identify each by its own bus and keep the IDF
# image parser, bounds checks and linker section placements intact.
idf_component_get_property(korvo_system_dir esp_system COMPONENT_DIR)
set(korvo_image_source "${korvo_system_dir}/port/image_process.c")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${korvo_image_source}")
file(READ "${korvo_image_source}" korvo_original)
set(korvo_match [=[#if CONFIG_SPIRAM_FLASH_LOAD_TO_PSRAM
    if (load_addr >= SOC_DRAM_PSRAM_ADDRESS_LOW]=])
set(korvo_segments [=[#if CONFIG_PXA_KORVO_PSRAM_UI
    if (load_addr >= SOC_DRAM_FLASH_ADDRESS_LOW && load_addr < SOC_DRAM_FLASH_ADDRESS_HIGH) {
        s_flash_irom_paddr_start = data_addr;
        (*cnt)++;
    } else if (load_addr >= SOC_DRAM_PSRAM_ADDRESS_LOW && load_addr < SOC_DRAM_PSRAM_ADDRESS_HIGH) {
        s_flash_drom_paddr_start = data_addr;
        (*cnt)++;
    }
#elif CONFIG_SPIRAM_FLASH_LOAD_TO_PSRAM
    if (load_addr >= SOC_DRAM_PSRAM_ADDRESS_LOW]=])
string(REPLACE "${korvo_match}" "${korvo_segments}" korvo_image "${korvo_original}")
if(korvo_image STREQUAL korvo_original)
    message(FATAL_ERROR "Review ESP-IDF shared-bus XIP image parser for the Korvo UI profile")
endif()
get_target_property(korvo_sources ${korvo_system} SOURCES)
list(FILTER korvo_sources EXCLUDE REGEX "(^|/)image_process[.]c$")
set(korvo_generated "${CMAKE_CURRENT_BINARY_DIR}/image_process.c")
file(CONFIGURE OUTPUT "${korvo_generated}" CONTENT "${korvo_image}" @ONLY)
list(APPEND korvo_sources "${korvo_generated}")
set_property(TARGET ${korvo_system} PROPERTY SOURCES "${korvo_sources}")
set(idf_sections "${CMAKE_BINARY_DIR}/esp-idf/esp_system/ld/sections.ld")
set(korvo_sections "${CMAKE_CURRENT_BINARY_DIR}/ui_sections.ld")
idf_build_get_property(korvo_python PYTHON)
add_custom_command(OUTPUT "${korvo_sections}"
    COMMAND "${korvo_python}" "${CMAKE_CURRENT_LIST_DIR}/ui_linker_layout.py"
        "${idf_sections}" "${korvo_sections}" "${CONFIG_MMU_PAGE_SIZE}"
    DEPENDS "${idf_sections}" "${CMAKE_CURRENT_LIST_DIR}/ui_linker_layout.py" VERBATIM)
add_custom_target(korvo_ui_linker_layout DEPENDS "${korvo_sections}")
get_target_property(korvo_options ${korvo_system} INTERFACE_LINK_OPTIONS)
list(FIND korvo_options "SHELL:-T sections.ld" korvo_section_index)
if(korvo_section_index LESS 0)
    message(FATAL_ERROR "Review the ESP-IDF section layout for the Korvo UI profile")
endif()
list(REMOVE_AT korvo_options ${korvo_section_index})
list(INSERT korvo_options ${korvo_section_index} "SHELL:-T ${korvo_sections}")
set_property(TARGET ${korvo_system} PROPERTY INTERFACE_LINK_OPTIONS "${korvo_options}")
idf_build_set_property(__LINK_DEPENDS "${korvo_sections}" APPEND)

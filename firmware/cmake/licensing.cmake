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
        COMMAND "${pxa_python}" "${pxa_firmware}/../tools/audit-system-binaries.py"
            --map "${CMAKE_BINARY_DIR}/${CMAKE_PROJECT_NAME}.map"
            --idf-root "$ENV{IDF_PATH}"
            --firmware-root "${pxa_firmware}"
            --compiler "${CMAKE_C_COMPILER}"
            ${pxa_binary_audit_args}
        COMMENT "Checking linked prebuilt system licenses"
        VERBATIM)
    set_property(TARGET ${pxa_elf} APPEND PROPERTY LINK_DEPENDS
        "${pxa_firmware}/../tools/audit-system-binaries.py"
        "${pxa_firmware}/../tools/system-binary-licenses.json")
    if(pxa_esp_openh264_dir)
        set_property(TARGET ${pxa_elf} APPEND PROPERTY LINK_DEPENDS "${pxa_esp_openh264_dir}/LICENSE")
    endif()

    add_custom_command(TARGET ${pxa_elf} POST_BUILD
        COMMAND "${pxa_python}" "${pxa_firmware}/../tools/audit-codec-memory.py"
            --elf "$<TARGET_FILE:${pxa_elf}>"
            --map "${CMAKE_BINARY_DIR}/${CMAKE_PROJECT_NAME}.map"
            --codec-dir "${pxa_firmware}/managed_components/espressif__esp_audio_codec/lib/${IDF_TARGET}"
            --readelf "${CMAKE_READELF}"
            --report "${CMAKE_BINARY_DIR}/codec-memory-audit.json"
        COMMENT "Checking codec allocations use the shared resource budget"
        VERBATIM)
    set_property(TARGET ${pxa_elf} APPEND PROPERTY LINK_DEPENDS
        "${pxa_firmware}/../tools/audit-codec-memory.py")
endif()

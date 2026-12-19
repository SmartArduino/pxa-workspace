include("${CMAKE_CURRENT_LIST_DIR}/bluetooth/profile.cmake")
include("${CMAKE_CURRENT_LIST_DIR}/h264_decoder.cmake")
if(pxa_esp_openh264_dir)
    list(APPEND EXTRA_COMPONENT_DIRS "${pxa_esp_openh264_dir}")
    list(APPEND SDKCONFIG_DEFAULTS
        "${pxa_firmware}/components/pxa_video_codecs/sdkconfig.esp_openh264.defaults")
    set(board_codec_defaults
        "${pxa_board_dir}/sdkconfig.esp_openh264.defaults")
    if(EXISTS "${board_codec_defaults}")
        list(APPEND SDKCONFIG_DEFAULTS "${board_codec_defaults}")
    endif()
endif()

# A board may need to override codec optimization or select a flash layout.
if(EXISTS "${pxa_board_dir}/build_profile.cmake")
    include("${pxa_board_dir}/build_profile.cmake")
endif()
include("${CMAKE_CURRENT_LIST_DIR}/tuning.cmake")

idf_build_get_property(pxa_serialize_input PXA_SERIALIZE_INPUT)
if("${pxa_serialize_input}" STREQUAL "OFF")
    # The product already serializes every LVGL read, including wake events.
    idf_component_register()
    return()
endif()
idf_component_register(SRCS "lvgl_serialized_input.c" PRIV_REQUIRES lvgl)
if(CONFIG_PXA_ENABLED)
    # esp_lvgl_port can be the first caller and link after the IDF archive
    # group. Pull the wrapper in even when the board never reads input itself.
    target_link_options(${COMPONENT_LIB} INTERFACE
        "-Wl,--wrap=lv_indev_read" "-Wl,--undefined=__wrap_lv_indev_read")
endif()

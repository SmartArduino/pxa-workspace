idf_component_register(
    SRCS "../../../espp4-a/bootloader_components/espp4_a_boot/backlight.c"
    PRIV_INCLUDE_DIRS "../../include" "../../../espp4-a/include"
    PRIV_REQUIRES esp_rom esp_hal_gpio)
target_compile_definitions(${COMPONENT_LIB} PRIVATE PXA_ESPP4_RT_PXA=1)

idf_component_register(
    SRCS "../../../espp4-a/bootloader_components/espp4_a_boot/backlight.c"
    PRIV_INCLUDE_DIRS "../../include"
    PRIV_REQUIRES esp_rom esp_hal_gpio)

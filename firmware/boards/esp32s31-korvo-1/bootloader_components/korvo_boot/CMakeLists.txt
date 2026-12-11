idf_component_register(SRCS "ws2812.c" PRIV_INCLUDE_DIRS "../../include"
                       PRIV_REQUIRES esp_rom esp_hal_gpio esp_hal_rmt log)

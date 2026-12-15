idf_component_register(SRCS "manager.cc" "profiles.cc" "portal.cc"
    INCLUDE_DIRS "include"
    REQUIRES esp_wifi esp_netif
    PRIV_REQUIRES esp_event esp_timer esp_http_server esp_hw_support nvs_flash lwip)
target_compile_options(${COMPONENT_LIB} PRIVATE -Os)

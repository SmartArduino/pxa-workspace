idf_build_get_property(manager PXA_EMBED_MANAGER)
set(sources "embed.c" "apps.c" "storage.c")
if(manager)
    list(APPEND sources "manager.c")
endif()
idf_component_register(SRCS ${sources} INCLUDE_DIRS "include"
    REQUIRES pxa pxa_port lvgl pxa_system_standard pxa_system_esp
    PRIV_REQUIRES pxa_system_renderer_lvgl pxa_lvgl_input esp_hw_support esp_partition joltwallet__littlefs)
if(manager)
    target_compile_definitions(${COMPONENT_LIB} PUBLIC PXA_EMBED_MANAGER=1)
endif()

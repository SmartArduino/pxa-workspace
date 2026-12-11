# Carrier-specific peripherals used by the shared ESPP4-A port.
idf_component_register(SRCS "src/doit_rt_pxa_input.cc" "src/doit_rt_pxa_peripherals.cc"
    INCLUDE_DIRS "include"
    PRIV_REQUIRES esp_driver_gpio esp_timer pxa pxa_system_reference_ui)
if(PXA_DOIT_RT_PXA_IMU_DIAGNOSTICS)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE PXA_DOIT_RT_PXA_IMU_DIAGNOSTICS=1)
endif()
if(PXA_DOIT_RT_PXA_INPUT_DIAGNOSTICS)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE PXA_DOIT_RT_PXA_INPUT_DIAGNOSTICS=1)
endif()

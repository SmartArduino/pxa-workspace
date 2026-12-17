idf_component_register(SRCS "pxa_port.c" INCLUDE_DIRS "include")
target_include_directories(${COMPONENT_LIB} PRIVATE
    "${CMAKE_CURRENT_LIST_DIR}/../../../../deps/pxa-system/libpxa/include")

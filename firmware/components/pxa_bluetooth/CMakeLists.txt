# IDF resolves component dependencies before it has loaded sdkconfig. Keep bt
# in the target graph for S3/S31; IDF itself excludes disabled stack sources.
idf_build_get_property(bt_target IDF_TARGET)
set(bt_dependencies)
if(bt_target MATCHES "^(esp32s3|esp32s31)$")
    list(APPEND bt_dependencies bt)
endif()
include("${CMAKE_CURRENT_LIST_DIR}/../../cmake/bluetooth/backend.cmake")
if(pxa_bt_backend)
    set(bt_sources "service.c" "${pxa_bt_backend}")
endif()
idf_component_register(SRCS ${bt_sources} INCLUDE_DIRS "include"
    REQUIRES pxa_system_core PRIV_REQUIRES ${bt_dependencies})

# Runs after sdkconfig is available and before any component is compiled.
include("${CMAKE_CURRENT_LIST_DIR}/../../cmake/bluetooth/backend.cmake")
if(pxa_bt_backend)
    idf_build_set_property(PXA_BLUETOOTH_PROVIDER ON)
endif()

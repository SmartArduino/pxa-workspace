set(pxa_board_dir "${pxa_firmware}/boards/${PXA_BOARD}")
if(NOT EXISTS "${PXSYS_ROOT}/CMakeLists.txt")
    message(FATAL_ERROR "PXSYS_ROOT must contain an initialized pxa-system checkout")
endif()
if(NOT EXISTS "${pxa_board_dir}/CMakeLists.txt")
    message(FATAL_ERROR "Unknown PXA_BOARD: ${PXA_BOARD}")
endif()
if(NOT EXISTS "${pxa_board_dir}/board.cmake")
    message(FATAL_ERROR "Board ${PXA_BOARD} must provide board.cmake metadata")
endif()
include("${pxa_board_dir}/board.cmake")
if(PXA_BOARD_MAINTENANCE_STATUS STREQUAL "retired")
    message(WARNING "Board ${PXA_BOARD} is no longer maintained or released. Maintained hardware profile: ${PXA_BOARD_SUCCESSOR}. Profiles are not interchangeable between hardware revisions.")
endif()
if(NOT DEFINED PXA_BOARD_TARGET)
    message(FATAL_ERROR "Board ${PXA_BOARD} must set PXA_BOARD_TARGET")
endif()
if(NOT DEFINED PXA_BOARD_COMPONENT)
    message(FATAL_ERROR "Board ${PXA_BOARD} must set PXA_BOARD_COMPONENT")
endif()

# The target must be known before ESP-IDF starts component discovery. Board
# builds have independent build directories, so the board is authoritative.
set(IDF_TARGET "${PXA_BOARD_TARGET}" CACHE STRING "ESP-IDF target" FORCE)

option(PXA_ENABLE_WIFI_LOCATION "Expose permission-controlled Wi-Fi positioning snapshots"
    ${PXA_BOARD_WIFI_LOCATION_DEFAULT})

get_filename_component(pxa_workspace "${pxa_firmware}/.." ABSOLUTE)
include("${pxa_workspace}/host/esp-idf/cmake/components.cmake")
pxa_collect_idf_components(pxa_components "${pxa_workspace}" "${PXSYS_ROOT}" PRODUCT)
list(APPEND EXTRA_COMPONENT_DIRS "${pxa_board_dir}" ${pxa_components})

set(SDKCONFIG_DEFAULTS
    "${pxa_firmware}/sdkconfig.defaults"
    ${PXA_BOARD_SDKCONFIG_BASE}
    "${pxa_board_dir}/sdkconfig.defaults")

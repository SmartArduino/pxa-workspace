# Keep the IDF checkout untouched. Extend only the VFS read-only link-map
# creation path, with its existing lock, allocation and close ownership.
idf_component_get_property(pxa_fatfs_dir fatfs COMPONENT_DIR)
idf_component_get_property(pxa_fatfs_lib fatfs COMPONENT_LIB)
set(pxa_fatfs_input "${pxa_fatfs_dir}/vfs/vfs_fat.c")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${pxa_fatfs_input}")
file(READ "${pxa_fatfs_input}" pxa_fatfs_source)
set(pxa_fatfs_linkmap "res = f_lseek(file, CREATE_LINKMAP);")
string(FIND "${pxa_fatfs_source}" "${pxa_fatfs_linkmap}" pxa_fatfs_call_at)
if(pxa_fatfs_call_at EQUAL -1)
    message(WARNING "ESP-IDF FatFs VFS link-map creation has changed. Using its original fast-seek implementation.")
    return()
endif()
string(REPLACE "#include \"ff.h\"" "#include \"ff.h\"\n#include \"fatfs_fragmented_reads.h\""
    pxa_fatfs_source "${pxa_fatfs_source}")
string(REPLACE "${pxa_fatfs_linkmap}" "res = pxa_fat_create_linkmap(file);"
    pxa_fatfs_source "${pxa_fatfs_source}")
set(pxa_fatfs_output "${CMAKE_CURRENT_BINARY_DIR}/pxa-idf-fatfs/vfs_fat.c")
get_target_property(pxa_fatfs_sources ${pxa_fatfs_lib} SOURCES)
list(FILTER pxa_fatfs_sources EXCLUDE REGEX "(^|/)vfs_fat[.]c$")
list(APPEND pxa_fatfs_sources "${pxa_fatfs_output}")
file(GENERATE OUTPUT "${pxa_fatfs_output}" CONTENT "${pxa_fatfs_source}")
set_property(TARGET ${pxa_fatfs_lib} PROPERTY SOURCES "${pxa_fatfs_sources}")
target_include_directories(${pxa_fatfs_lib} PRIVATE
    "${CMAKE_CURRENT_LIST_DIR}" "${pxa_fatfs_dir}/vfs")

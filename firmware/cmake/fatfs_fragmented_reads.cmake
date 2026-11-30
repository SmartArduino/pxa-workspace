# Keep the IDF checkout untouched. Use the existing VFS locks and close
# ownership for read-only link maps, creating them only when seeking.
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

set(pxa_fatfs_eager_start "\n#ifdef CONFIG_FATFS_USE_FASTSEEK\n    FIL* file = &fat_ctx->files[fd];\n    //fast-seek")
set(pxa_fatfs_eager_end "\n#endif\n\n    // O_APPEND need to be stored")
set(pxa_fatfs_pread_seek [=[    FRESULT f_res = f_lseek(file, offset);

    if (f_res != FR_OK) {
        ESP_LOGD(TAG, "%s: fresult=%d", __func__, f_res);
        errno = fresult_to_errno(f_res);
        goto pread_release;]=])
set(pxa_fatfs_pread_restore [=[    f_res = f_lseek(file, prev_pos);
    if (f_res != FR_OK) {
        ESP_LOGD(TAG, "%s: fresult=%d", __func__, f_res);
        if (ret >= 0) {
            errno = fresult_to_errno(f_res);
        } // else f_read failed]=])
set(pxa_fatfs_lseek "    FRESULT res = f_lseek(file, new_pos);")
set(pxa_fatfs_getfl "            result = fat_ctx->flags[fd];")
set(pxa_fatfs_lazy_supported TRUE)
foreach(anchor eager_start eager_end pread_seek pread_restore lseek getfl)
    string(FIND "${pxa_fatfs_source}" "${pxa_fatfs_${anchor}}" pxa_fatfs_anchor_at)
    if(pxa_fatfs_anchor_at EQUAL -1)
        set(pxa_fatfs_lazy_supported FALSE)
    endif()
endforeach()
if(pxa_fatfs_lazy_supported)
    string(FIND "${pxa_fatfs_source}" "${pxa_fatfs_eager_start}" eager_start)
    string(FIND "${pxa_fatfs_source}" "${pxa_fatfs_eager_end}" eager_end)
    math(EXPR eager_end "${eager_end} + 7") # Include the closing newline and #endif.
    string(SUBSTRING "${pxa_fatfs_source}" 0 ${eager_start} prefix)
    string(SUBSTRING "${pxa_fatfs_source}" ${eager_end} -1 suffix)
    string(CONCAT pxa_fatfs_source "${prefix}" "${suffix}")
    string(REPLACE "${pxa_fatfs_pread_seek}"
        "    pxa_fat_prepare_seek(file, &fat_ctx->flags[fd], offset, false);\n${pxa_fatfs_pread_seek}"
        pxa_fatfs_source "${pxa_fatfs_source}")
    string(REPLACE "${pxa_fatfs_pread_restore}"
        "    pxa_fat_prepare_seek(file, &fat_ctx->flags[fd], prev_pos, false);\n${pxa_fatfs_pread_restore}"
        pxa_fatfs_source "${pxa_fatfs_source}")
    string(REPLACE "${pxa_fatfs_lseek}"
        "    pxa_fat_prepare_seek(file, &fat_ctx->flags[fd], new_pos, true);\n${pxa_fatfs_lseek}"
        pxa_fatfs_source "${pxa_fatfs_source}")
    string(REPLACE "${pxa_fatfs_getfl}"
        "            result = fat_ctx->flags[fd] & ~PXA_FAT_LINKMAP_ATTEMPTED;"
        pxa_fatfs_source "${pxa_fatfs_source}")
else()
    message(WARNING "ESP-IDF FatFs VFS has changed. Keeping eager fast seek with fragmented file support.")
endif()

set(pxa_fatfs_output "${CMAKE_CURRENT_BINARY_DIR}/pxa-idf-fatfs/vfs_fat.c")
get_target_property(pxa_fatfs_sources ${pxa_fatfs_lib} SOURCES)
list(FILTER pxa_fatfs_sources EXCLUDE REGEX "(^|/)vfs_fat[.]c$")
list(APPEND pxa_fatfs_sources "${pxa_fatfs_output}")
file(GENERATE OUTPUT "${pxa_fatfs_output}" CONTENT "${pxa_fatfs_source}")
set_property(TARGET ${pxa_fatfs_lib} PROPERTY SOURCES "${pxa_fatfs_sources}")
target_include_directories(${pxa_fatfs_lib} PRIVATE
    "${CMAKE_CURRENT_LIST_DIR}" "${pxa_fatfs_dir}/vfs")

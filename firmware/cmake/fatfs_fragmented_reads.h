#pragma once

#if FF_USE_FASTSEEK
#include "esp_log.h"

/* A fragmented file can outgrow the default table. FatFs reports the exact
 * required word count in entry zero. Keep the common allocation small and
 * limit the retry to 32 KiB per open file. VFS owns the resulting pointer. */
static FRESULT pxa_fat_create_linkmap(FIL *file)
{
    const DWORD capacity = file->cltbl[0];
    const FRESULT result = f_lseek(file, CREATE_LINKMAP);
    const DWORD required = file->cltbl[0];
    if (result != FR_NOT_ENOUGH_CORE || required <= capacity ||
        required > (32u * 1024u) / sizeof(DWORD)) {
        return result;
    }

    DWORD *larger = ff_memalloc(required * sizeof(*larger));
    if (!larger) {
        return result;
    }
    ff_memfree(file->cltbl);
    file->cltbl = larger;
    larger[0] = required;
    const FRESULT retry = f_lseek(file, CREATE_LINKMAP);
    if (retry == FR_OK) {
        ESP_LOGI("vfs_fat_open", "fast-seek link map grew from %lu to %lu entries",
                 (unsigned long)capacity, (unsigned long)required);
    }
    return retry;
}
#endif

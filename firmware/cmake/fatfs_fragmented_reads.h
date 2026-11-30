// SPDX-License-Identifier: Apache-2.0
#pragma once

#if FF_USE_FASTSEEK
#include <fcntl.h>
#include <stdbool.h>
#include <stdint.h>
#include <sys/types.h>
#include "esp_log.h"

/* Private bit in the VFS's existing descriptor flags. fcntl hides it. */
#define PXA_FAT_LINKMAP_ATTEMPTED (UINT32_C(1) << 31)
_Static_assert(!(PXA_FAT_LINKMAP_ATTEMPTED & (O_ACCMODE | O_APPEND | O_NONBLOCK)),
               "FatFs private descriptor flag overlaps a public flag");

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

/* Called with the VFS lock held. An explicit rewind after a full read can
 * start a random-access phase, such as cartridge paging after verification.
 * Build the map at that boundary so the first page does not have to build it. */
static inline void pxa_fat_prepare_seek(FIL *file, uint32_t *flags, off_t position,
                                       bool prepare_after_full_read)
{
    const uint64_t cursor = f_tell(file);
    if ((*flags & (O_ACCMODE | PXA_FAT_LINKMAP_ATTEMPTED)) != O_RDONLY ||
        position < 0 || (uint64_t)position == cursor ||
        (!position && (!prepare_after_full_read || cursor != f_size(file)))) {
        return;
    }
    *flags |= PXA_FAT_LINKMAP_ATTEMPTED;
    const DWORD capacity = CONFIG_FATFS_FAST_SEEK_BUFFER_SIZE;
    file->cltbl = ff_memalloc(capacity * sizeof(*file->cltbl));
    if (!file->cltbl) return;
    file->cltbl[0] = capacity;
    if (pxa_fat_create_linkmap(file) != FR_OK) {
        ff_memfree(file->cltbl);
        file->cltbl = NULL;
    }
}
#endif

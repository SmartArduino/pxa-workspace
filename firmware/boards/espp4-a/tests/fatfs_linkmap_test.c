// SPDX-License-Identifier: Apache-2.0
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#define FF_USE_FASTSEEK 1
#define CONFIG_FATFS_FAST_SEEK_BUFFER_SIZE 64
#define CREATE_LINKMAP UINT64_MAX
typedef uint32_t DWORD;
typedef struct { uint64_t cursor, size; DWORD *cltbl; } FIL;
typedef enum { FR_OK, FR_NOT_ENOUGH_CORE, FR_DISK_ERR } FRESULT;
#define f_tell(file) ((file)->cursor)
#define f_size(file) ((file)->size)

static unsigned allocations, live, maps, fail_allocation;
static DWORD required, allocated_words;
static FRESULT map_error;

static void *ff_memalloc(size_t bytes)
{
    if (++allocations == fail_allocation) return NULL;
    void *allocation = malloc(bytes);
    assert(allocation);
    ++live;
    allocated_words = bytes / sizeof(DWORD);
    return allocation;
}

static void ff_memfree(void *allocation)
{
    if (allocation) {
        assert(live);
        --live;
        free(allocation);
    }
}

static FRESULT f_lseek(FIL *file, uint64_t position)
{
    assert(position == CREATE_LINKMAP && file->cltbl);
    ++maps;
    assert(file->cltbl[0] == allocated_words);
    file->cltbl[0] = required;
    if (map_error != FR_OK) return map_error;
    return required > allocated_words ? FR_NOT_ENOUGH_CORE : FR_OK;
}

void test_log(const char *tag, const char *format, ...)
{
    (void)tag;
    (void)format;
}

#include "fatfs_fragmented_reads.h"

static void check_failed_map(unsigned fail_at, DWORD words, FRESULT error,
                             unsigned expected_maps)
{
    allocations = maps = 0;
    fail_allocation = fail_at;
    required = words;
    map_error = error;
    FIL file = {.cursor = 256};
    uint32_t flags = O_RDONLY;
    pxa_fat_prepare_seek(&file, &flags, 8192, true);
    assert(!file.cltbl && !live && file.cursor == 256);
    assert(maps == expected_maps && (flags & PXA_FAT_LINKMAP_ATTEMPTED));
    const unsigned previous_allocations = allocations;
    pxa_fat_prepare_seek(&file, &flags, 16384, true);
    assert(allocations == previous_allocations && maps == expected_maps);
}

int main(void)
{
    FIL file = {.cursor = 512, .size = 65536};
    uint32_t flags = O_RDONLY | O_NONBLOCK;
    pxa_fat_prepare_seek(&file, &flags, 512, true);
    pxa_fat_prepare_seek(&file, &flags, 0, true);
    pxa_fat_prepare_seek(&file, &flags, -1, true);
    assert(!allocations && !maps && flags == (O_RDONLY | O_NONBLOCK));
    const uint32_t writes[] = {O_WRONLY, O_RDWR};
    for (size_t i = 0; i < sizeof(writes) / sizeof(writes[0]); ++i) {
        const uint32_t access = writes[i];
        uint32_t writable = access | O_APPEND;
        pxa_fat_prepare_seek(&file, &writable, 8192, true);
        assert(!allocations && !maps && writable == (access | O_APPEND));
    }
    required = 130;
    pxa_fat_prepare_seek(&file, &flags, 8192, false);
    assert(live == 1 && allocations == 2 && maps == 2);
    assert(file.cltbl[0] == 130 && file.cursor == 512);
    assert((flags & ~PXA_FAT_LINKMAP_ATTEMPTED) == (O_RDONLY | O_NONBLOCK));
    pxa_fat_prepare_seek(&file, &flags, 16384, true);
    assert(maps == 2);
    ff_memfree(file.cltbl);
    file.cltbl = NULL;
    flags = O_RDONLY;
    required = 4;
    file.cursor = file.size;
    pxa_fat_prepare_seek(&file, &flags, 0, false);
    assert(allocations == 2 && maps == 2);
    pxa_fat_prepare_seek(&file, &flags, 0, true);
    assert(live == 1 && allocations == 3 && maps == 3);
    assert(file.cursor == file.size);
    pxa_fat_prepare_seek(&file, &flags, 32768, false);
    assert(maps == 3);
    ff_memfree(file.cltbl);
    assert(!live);

    check_failed_map(1, 4, FR_OK, 0);
    check_failed_map(2, 130, FR_OK, 1);
    check_failed_map(0, 16384, FR_OK, 1);
    check_failed_map(0, 4, FR_DISK_ERR, 1);
    puts("FatFs: lazy read-only link maps, bounded growth, fallback and descriptor reuse passed");
}

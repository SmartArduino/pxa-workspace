// SPDX-License-Identifier: MIT
#pragma once
#include <cstdint>
#include <cstdio>
#include <esp_vfs_fat.h>
#include <pxa/pxa_esp_storage.h>

namespace pxa_board {
struct FatGeometry {
    uint32_t allocation_unit = 0;
    uint64_t total_bytes = 0;
    uint64_t free_bytes = 0;
    uint8_t known = 0;
};

// At mount time the board owns the filesystem. Opening its root exposes the
// cluster geometry without causing FatFS to walk an uncached allocation table.
inline FatGeometry ReadMountedFatGeometry(unsigned drive) {
    char root[16];
    std::snprintf(root, sizeof(root), "%u:/", drive);
    FF_DIR directory{};
    FatGeometry geometry;
    if (f_opendir(&directory, root) != FR_OK) return geometry;
    const FATFS* fs = directory.obj.fs;
#if FF_MAX_SS != FF_MIN_SS
    const uint32_t sector_size = fs->ssize;
#else
    const uint32_t sector_size = FF_MIN_SS;
#endif
    if (fs->n_fatent >= 2 && fs->csize && sector_size) {
        const auto clusters = fs->n_fatent - 2;
        geometry.allocation_unit = uint32_t(fs->csize) * sector_size;
        geometry.total_bytes = uint64_t(geometry.allocation_unit) * clusters;
        geometry.known = PXA_VOLUME_TOTAL_KNOWN;
        if (fs->free_clst <= clusters) {
            geometry.free_bytes = uint64_t(geometry.allocation_unit) * fs->free_clst;
            geometry.known |= PXA_VOLUME_FREE_KNOWN;
        }
    }
    f_closedir(&directory);
    return geometry;
}
} // namespace pxa_board

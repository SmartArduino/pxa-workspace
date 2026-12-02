// SPDX-License-Identifier: Apache-2.0
#include "lfs.h"

#include <errno.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define BLOCK_BYTES 4096u
#define EXTENT_BYTES 65536u

// The parent fetches sparse extents on demand and returns one status byte.
static int read_image(const struct lfs_config *config, lfs_block_t block,
                      lfs_off_t off, void *output, lfs_size_t bytes) {
    const bool dense = *(const bool *)config->context;
    const uint64_t offset = (uint64_t)block * BLOCK_BYTES + off;
    char path[40] = "private-image/private.lfs";
    const uint32_t extent = (uint32_t)(offset / EXTENT_BYTES);
    if (!dense)
        snprintf(path, sizeof(path), "private-image/b%08" PRIx32, extent);
    FILE *image = fopen(path, "rb");
    if (!image && !dense && errno == ENOENT) {
        printf("b%08" PRIx32 "\n", extent);
        fflush(stdout);
        switch (getchar()) {
            case '0':
                memset(output, 0xff, bytes);
                return 0;
            case '1':
                image = fopen(path, "rb");
                break;
            default:
                return LFS_ERR_IO;
        }
    }
    if (!image) return LFS_ERR_IO;
    const long position = (long)(dense ? offset : offset % EXTENT_BYTES);
    const bool read_ok = fseek(image, position, SEEK_SET) == 0 &&
                         fread(output, 1, bytes, image) == bytes;
    fclose(image);
    return read_ok ? 0 : LFS_ERR_IO;
}

static int extract_photo(lfs_t *filesystem, const char *name) {
    char path[40];
    const int length = snprintf(path, sizeof(path), "/album/%s", name);
    if (length < 0 || (size_t)length >= sizeof(path)) return LFS_ERR_INVAL;

    lfs_file_t photo;
    int status = lfs_file_open(filesystem, &photo, path, LFS_O_RDONLY);
    if (status) return status;
    FILE *output = fopen(name, "wb");
    if (output) {
        unsigned char buffer[BLOCK_BYTES];
        lfs_ssize_t count;
        while ((count = lfs_file_read(filesystem, &photo, buffer, sizeof(buffer))) > 0) {
            if (fwrite(buffer, 1, (size_t)count, output) != (size_t)count) {
                count = LFS_ERR_IO;
                break;
            }
        }
        status = count < 0 ? (int)count : 0;
        if (fclose(output) != 0) status = LFS_ERR_IO;
    } else {
        status = LFS_ERR_IO;
    }
    const int closed = lfs_file_close(filesystem, &photo);
    if (status || closed) remove(name);
    return status ? status : closed;
}

int main(int argc, char **argv) {
    if (argc < 4) return EXIT_FAILURE;
    bool dense = strcmp(argv[1], "dense") == 0;
    const struct lfs_config config = {
        .context = &dense,
        .read = read_image,
        .read_size = 512,
        .prog_size = 512,
        .block_size = BLOCK_BYTES,
        .block_count = strtoul(argv[2], NULL, 10),
        .cache_size = BLOCK_BYTES,
        .lookahead_size = 128,
        .block_cycles = 512,
    };
    lfs_t filesystem;
    int status = lfs_mount(&filesystem, &config);
    if (status) {
        fprintf(stderr, "Mounting the private image failed (%d)\n", status);
        return EXIT_FAILURE;
    }
    for (int i = 3; i < argc; ++i) {
        status = extract_photo(&filesystem, argv[i]);
        if (status) {
            fprintf(stderr, "Extracting %s failed (%d)\n", argv[i], status);
            break;
        }
    }
    const int unmounted = lfs_unmount(&filesystem);
    return status || unmounted ? EXIT_FAILURE : EXIT_SUCCESS;
}

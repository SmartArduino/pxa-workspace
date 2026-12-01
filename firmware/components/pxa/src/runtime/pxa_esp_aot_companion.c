#include "pxa_esp_aot_companion.h"

#include <stdlib.h>
#include <string.h>

#ifdef ESP_PLATFORM
#include "esp_heap_caps.h"
#endif
#include "lz4.h"
#include "mbedtls/md.h"

enum {
    HEADER_BYTES = 12,
    BLOCK_BYTES = 16 * 1024,
    BLOCK_DESCRIPTOR_BYTES = 4,
    MAX_BLOCKS = 4096
};
static const uint8_t suffix[] = ".pxl";

typedef struct {
    pxa_wamr_artifact_reader_t source;
    mbedtls_md_context_t sha256;
    const uint8_t *expected_digest;
    uint8_t *input;
    uint8_t *staging;
    uint64_t stored_offset;
    uint32_t expanded_size;
    uint32_t expanded_offset;
    uint32_t block_count;
    uint32_t block_index;
    uint16_t block_offset;
    uint8_t table[];
} companion_reader_t;

static void *scratch_allocate(size_t size) {
#ifdef ESP_PLATFORM
    return heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#else
    return malloc(size);
#endif
}

static uint16_t u16(const uint8_t *p) {
    return (uint16_t)(p[0] | (p[1] << 8));
}

static uint32_t u32(const uint8_t *p) {
    return (uint32_t)u16(p) | ((uint32_t)u16(p + 2) << 16);
}

static pxa_status_t read_exact(pxa_wamr_artifact_reader_t *source,
                               uint64_t offset, uint8_t *output, size_t size) {
    while (size) {
        size_t got = 0;
        pxa_status_t status = source->read_at(source->context, offset, output, size, &got);
        if (status != PXA_STATUS_OK) return status;
        if (!got || got > size) return PXA_STATUS_IO_ERROR;
        offset += got;
        output += got;
        size -= got;
    }
    return PXA_STATUS_OK;
}

static void close_companion(void *context) {
    companion_reader_t *reader = context;
    reader->source.close(reader->source.context);
    mbedtls_md_free(&reader->sha256);
    free(reader->staging);
    free(reader);
}

static pxa_status_t decode_block(companion_reader_t *reader, uint8_t *output,
                                 uint16_t expanded, uint16_t stored) {
    uint8_t *input = stored == expanded ? output : reader->input;
    pxa_status_t status = read_exact(&reader->source, reader->stored_offset, input, stored);
    if (status != PXA_STATUS_OK) return status;
    reader->stored_offset += stored;
    if (input != output && LZ4_decompress_safe((const char *)input, (char *)output,
                                                stored, expanded) != expanded)
        return PXA_STATUS_IO_ERROR;
    return PXA_STATUS_OK;
}

static pxa_status_t read_companion(void *context, uint64_t offset, uint8_t *output,
                                  size_t capacity, size_t *size) {
    companion_reader_t *reader = context;
    *size = 0;
    if (offset != reader->expanded_offset || capacity > reader->expanded_size - offset)
        return PXA_STATUS_IO_ERROR;
    if (!capacity) return PXA_STATUS_OK;

    size_t written = 0;
    while (written < capacity) {
        const uint8_t *item = reader->table + reader->block_index * BLOCK_DESCRIPTOR_BYTES;
        const uint16_t expanded = u16(item);
        const uint16_t stored = u16(item + 2);
        size_t remaining = capacity - written;
        if (!reader->block_offset && remaining >= expanded) {
            pxa_status_t status = decode_block(reader, output + written, expanded, stored);
            if (status != PXA_STATUS_OK) return status;
            written += expanded;
            ++reader->block_index;
        } else {
            if (!reader->block_offset) {
                if (!reader->staging) reader->staging = scratch_allocate(BLOCK_BYTES);
                if (!reader->staging) return PXA_STATUS_RESOURCE_LIMIT;
                pxa_status_t status = decode_block(reader, reader->staging, expanded, stored);
                if (status != PXA_STATUS_OK) return status;
            }
            const size_t pending = expanded - reader->block_offset;
            const size_t count = remaining < pending ? remaining : pending;
            memcpy(output + written, reader->staging + reader->block_offset, count);
            written += count;
            reader->block_offset += (uint16_t)count;
            if (reader->block_offset == expanded) {
                reader->block_offset = 0;
                ++reader->block_index;
            }
        }
    }
    if (mbedtls_md_update(&reader->sha256, output, written) != 0)
        return PXA_STATUS_INTERNAL;
    reader->expanded_offset += (uint32_t)written;
    if (reader->expanded_offset == reader->expanded_size) {
        uint8_t digest[32];
        if (mbedtls_md_finish(&reader->sha256, digest) != 0)
            return PXA_STATUS_INTERNAL;
        if (memcmp(digest, reader->expected_digest, sizeof(digest)) != 0)
            return PXA_STATUS_DENIED;
    }
    *size = written;
    return PXA_STATUS_OK;
}

static int valid_table(const companion_reader_t *reader) {
    uint64_t expanded_total = 0;
    uint64_t stored_total = reader->stored_offset;
    for (uint32_t i = 0; i < reader->block_count; ++i) {
        const uint8_t *item = reader->table + i * BLOCK_DESCRIPTOR_BYTES;
        const uint16_t expanded = u16(item);
        const uint16_t stored = u16(item + 2);
        if (!expanded || expanded > BLOCK_BYTES || !stored || stored > expanded)
            return 0;
        expanded_total += expanded;
        stored_total += stored;
    }
    return expanded_total == reader->expanded_size && stored_total == reader->source.size;
}

pxa_status_t pxa_esp_open_aot_companion(
    const pxa_package_manifest_t *manifest, const char *root, pxa_bytes_t path,
    pxa_wamr_artifact_reader_t *output) {
    const size_t suffix_size = sizeof(suffix) - 1;
    const size_t root_size = strlen(root);
    if (!manifest || !root_size || path.size <= root_size + 1 ||
        path.data[root_size] != '/' || memcmp(path.data, root, root_size) != 0)
        return PXA_STATUS_NOT_FOUND;

    uint8_t name[512];
    if (path.size >= sizeof(name) - suffix_size) return PXA_STATUS_NOT_FOUND;
    const size_t relative_offset = root_size + 1;
    const size_t relative_size = path.size - relative_offset;
    memcpy(name + relative_offset, path.data + relative_offset, relative_size);
    memcpy(name + path.size, suffix, suffix_size);
    const pxa_package_file_t *packed = pxa_package_file_find(manifest,
        (pxa_bytes_t){name + relative_offset, relative_size + suffix_size});
    if (!packed) return PXA_STATUS_NOT_FOUND;
    const pxa_package_file_t *raw = pxa_package_file_find(manifest,
        (pxa_bytes_t){path.data + relative_offset, relative_size});
    if (!raw || !raw->sha256 || raw->size > UINT32_MAX || packed->size >= raw->size)
        return PXA_STATUS_NOT_FOUND;

    memcpy(name, path.data, relative_offset);
    pxa_wamr_artifact_reader_t source = {0};
    pxa_status_t status = pxa_wamr_open_artifact_file(
        NULL, (pxa_bytes_t){name, path.size + suffix_size}, &source);
    if (status != PXA_STATUS_OK) return status;

    uint8_t header[HEADER_BYTES];
    status = PXA_STATUS_IO_ERROR;
    if (source.size == packed->size && source.size >= sizeof(header))
        status = read_exact(&source, 0, header, sizeof(header));
    uint32_t blocks = status == PXA_STATUS_OK ? u32(header + 8) : 0;
    size_t table_bytes = blocks <= MAX_BLOCKS ? blocks * BLOCK_DESCRIPTOR_BYTES : 0;
    if (status != PXA_STATUS_OK || memcmp(header, "PXL1", 4) != 0 ||
        u32(header + 4) != raw->size || !table_bytes ||
        sizeof(header) + table_bytes >= source.size) {
        source.close(source.context);
        return PXA_STATUS_IO_ERROR;
    }

    companion_reader_t *reader = scratch_allocate(sizeof(*reader) + table_bytes + BLOCK_BYTES);
    if (!reader) {
        source.close(source.context);
        return PXA_STATUS_RESOURCE_LIMIT;
    }
    *reader = (companion_reader_t){
        .source = source, .expected_digest = raw->sha256,
        .input = reader->table + table_bytes, .stored_offset = sizeof(header) + table_bytes,
        .expanded_size = (uint32_t)raw->size, .block_count = blocks,
    };
    mbedtls_md_init(&reader->sha256);
    status = read_exact(&source, sizeof(header), reader->table, table_bytes);
    if (status == PXA_STATUS_OK && !valid_table(reader))
        status = PXA_STATUS_IO_ERROR;
    if (status == PXA_STATUS_OK) {
        const mbedtls_md_info_t *info = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
        if (!info || mbedtls_md_setup(&reader->sha256, info, 0) != 0 ||
            mbedtls_md_starts(&reader->sha256) != 0)
            status = PXA_STATUS_INTERNAL;
    }
    if (status != PXA_STATUS_OK) {
        close_companion(reader);
        return status;
    }
    *output = (pxa_wamr_artifact_reader_t){
        .context = reader, .size = raw->size,
        .read_at = read_companion, .close = close_companion,
    };
    return PXA_STATUS_OK;
}

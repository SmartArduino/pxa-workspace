// SPDX-License-Identifier: MIT
#include "pxa_screenshot.h"

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <ctime>
#include <new>

#include <esp_heap_caps.h>
#include <esp_random.h>
#include <esp_rom_crc.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <miniz.h>
#include <sys/stat.h>
#include <unistd.h>

#include <pxa/pxa_esp_storage.h>
#include "pxa_board_api.h"
#include "sdkconfig.h"

namespace {
// Encoding and FAT VFS writes run on the same stack, including when the
// compressor flushes a buffer from inside its output callback.
constexpr uint32_t kScreenshotStackBytes = 12 * 1024;

struct CaptureJob {
    const pxa_board_port_t* board;
    uint16_t width, height;
    uint8_t rotation;
};

std::atomic<pxsys_status_t> result{PXSYS_STATUS_OK};

void StoreBe32(uint8_t* output, uint32_t value) {
    output[0] = uint8_t(value >> 24);
    output[1] = uint8_t(value >> 16);
    output[2] = uint8_t(value >> 8);
    output[3] = uint8_t(value);
}

bool WriteChunk(FILE* file, const char* type, const uint8_t* data, uint32_t size) {
    uint8_t header[8], footer[4];
    StoreBe32(header, size);
    for (unsigned i = 0; i < 4; ++i) header[4 + i] = uint8_t(type[i]);
    uint32_t checksum = esp_rom_crc32_le(0, header + 4, 4);
    if (size != 0) checksum = esp_rom_crc32_le(checksum, data, size);
    StoreBe32(footer, checksum);
    return fwrite(header, 1, sizeof(header), file) == sizeof(header) &&
        (size == 0 || fwrite(data, 1, size, file) == size) &&
        fwrite(footer, 1, sizeof(footer), file) == sizeof(footer);
}

mz_bool WriteImageData(const void* data, int size, void* context) {
    return size == 0 || WriteChunk(static_cast<FILE*>(context), "IDAT",
                                  static_cast<const uint8_t*>(data), uint32_t(size));
}

pxsys_status_t WritePng(FILE* file, const uint16_t* pixels, uint16_t width, uint16_t height) {
    constexpr uint32_t caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
    const size_t row_size = 1 + size_t(width) * 3;
    auto* row = static_cast<uint8_t*>(heap_caps_malloc(row_size, caps));
    auto* compressor = static_cast<tdefl_compressor*>(heap_caps_malloc(sizeof(tdefl_compressor), caps));
    if (row == nullptr || compressor == nullptr) {
        heap_caps_free(row);
        heap_caps_free(compressor);
        return PXSYS_STATUS_NO_MEMORY;
    }
    constexpr uint8_t signature[] = {137, 80, 78, 71, 13, 10, 26, 10};
    uint8_t header[13] = {0, 0, 0, 0, 0, 0, 0, 0, 8, 2};
    StoreBe32(header, width);
    StoreBe32(header + 4, height);
    bool ok = fwrite(signature, 1, sizeof(signature), file) == sizeof(signature) &&
        WriteChunk(file, "IHDR", header, sizeof(header)) &&
        tdefl_init(compressor, WriteImageData, file,
            TDEFL_WRITE_ZLIB_HEADER | TDEFL_GREEDY_PARSING_FLAG | 8) == TDEFL_STATUS_OKAY;
    row[0] = 1; // PNG Sub filter keeps solid UI colors and pixel art compact.
    for (uint32_t y = 0; ok && y < height; ++y) {
        unsigned previous_r = 0, previous_g = 0, previous_b = 0;
        uint8_t* out = row + 1;
        const uint16_t* source = pixels + size_t(y) * width;
        for (uint32_t x = 0; x < width; ++x) {
            const unsigned pixel = source[x];
            const unsigned r5 = pixel >> 11;
            const unsigned g6 = (pixel >> 5) & 63;
            const unsigned b5 = pixel & 31;
            const unsigned r = (r5 << 3) | (r5 >> 2);
            const unsigned g = (g6 << 2) | (g6 >> 4);
            const unsigned b = (b5 << 3) | (b5 >> 2);
            *out++ = uint8_t(r - previous_r);
            *out++ = uint8_t(g - previous_g);
            *out++ = uint8_t(b - previous_b);
            previous_r = r;
            previous_g = g;
            previous_b = b;
        }
        ok = tdefl_compress_buffer(compressor, row, row_size, TDEFL_NO_FLUSH) == TDEFL_STATUS_OKAY;
    }
    if (ok) {
        ok = tdefl_compress_buffer(compressor, nullptr, 0, TDEFL_FINISH) == TDEFL_STATUS_DONE &&
             WriteChunk(file, "IEND", nullptr, 0);
    }
    const int error = errno;
    heap_caps_free(compressor);
    heap_caps_free(row);
    if (ok) return PXSYS_STATUS_OK;
    return error == ENOSPC ? PXSYS_STATUS_RESOURCE_LIMIT : PXSYS_STATUS_INTERNAL;
}

bool EnsureDirectory(const char* path) {
    if (mkdir(path, 0755) == 0) return true;
    if (errno != EEXIST) return false;
    struct stat info = {};
    return stat(path, &info) == 0 && S_ISDIR(info.st_mode);
}

pxsys_status_t Save(const CaptureJob& job, const uint16_t* pixels) {
    char mount[PXA_ESP_STORAGE_PATH_BYTES];
    char pictures[PXA_ESP_STORAGE_PATH_BYTES + sizeof(CONFIG_PXA_MOUNT_POINT) + 12];
    if (pxa_esp_storage_media_mount(mount, sizeof(mount)) != PXA_STATUS_OK)
        return PXSYS_STATUS_UNAVAILABLE;
    snprintf(pictures, sizeof(pictures), "%s%s%s/Pictures", CONFIG_PXA_MOUNT_POINT,
             mount[0] ? "/" : "", mount);
    pxa_volume_info_t volume = {};
    if (pxa_esp_storage_resolve_volume(pictures, &volume) != PXA_STATUS_OK ||
        !(volume.capabilities & PXA_VOLUME_WRITE))
        return PXSYS_STATUS_UNAVAILABLE;
    char directory[sizeof(pictures) + sizeof("/Screenshots")];
    snprintf(directory, sizeof(directory), "%s/Screenshots", pictures);
    if (!EnsureDirectory(pictures) || !EnsureDirectory(directory))
        return errno == ENOSPC ? PXSYS_STATUS_RESOURCE_LIMIT : PXSYS_STATUS_UNAVAILABLE;

    char timestamp[20] = {};
    const time_t now = time(nullptr);
    struct tm calendar = {};
    if (localtime_r(&now, &calendar) && calendar.tm_year >= 120)
        (void)strftime(timestamp, sizeof(timestamp), "%Y%m%d-%H%M%S-", &calendar);
    char path[sizeof(directory) + 48], temporary[sizeof(path) + 6];
    // A random suffix also keeps names unique before the clock has synchronized.
    snprintf(path, sizeof(path), "%s/Screenshot-%s%08lx.png",
             directory, timestamp, static_cast<unsigned long>(esp_random()));
    struct stat info = {};
    if (stat(path, &info) == 0 || errno != ENOENT) return PXSYS_STATUS_UNAVAILABLE;
    snprintf(temporary, sizeof(temporary), "%s.tmp", path);
    FILE* file = fopen(temporary, "wb");
    if (file == nullptr)
        return errno == ENOSPC ? PXSYS_STATUS_RESOURCE_LIMIT : PXSYS_STATUS_INTERNAL;
    errno = 0;
    auto status = WritePng(file, pixels, job.width, job.height);
    if (fclose(file) != 0 && status == PXSYS_STATUS_OK)
        status = errno == ENOSPC ? PXSYS_STATUS_RESOURCE_LIMIT : PXSYS_STATUS_INTERNAL;
    if (status == PXSYS_STATUS_OK && rename(temporary, path) != 0)
        status = errno == ENOSPC ? PXSYS_STATUS_RESOURCE_LIMIT : PXSYS_STATUS_INTERNAL;
    if (status != PXSYS_STATUS_OK) unlink(temporary);
    return status;
}

bool DisplayMatches(const CaptureJob& job) {
    pxa_board_display_state_t display = {};
    if (!pxa_board_display_get_state(&display) || display.rotation != job.rotation)
        return false;
    const bool sideways = (display.rotation & 1u) != 0;
    return job.width == (sideways ? display.native_height : display.native_width) &&
           job.height == (sideways ? display.native_width : display.native_height);
}

void CaptureAndSave(void* context) {
    auto* request = static_cast<CaptureJob*>(context);
    const CaptureJob job = *request;
    delete request;
    const size_t count = size_t(job.width) * job.height;
    auto* pixels = static_cast<uint16_t*>(heap_caps_malloc(
        count * sizeof(uint16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    auto status = PXSYS_STATUS_NO_MEMORY;
    if (pixels != nullptr) {
        status = DisplayMatches(job) && job.board->capture_displayed_rgb565(job.board->context,
                     pixels, count) && DisplayMatches(job)
            ? Save(job, pixels) : PXSYS_STATUS_UNAVAILABLE;
        heap_caps_free(pixels);
    }
    result.store(status, std::memory_order_release);
    vTaskDelete(nullptr);
}
}

pxsys_status_t pxa_screenshot_start(void* context, uint16_t width, uint16_t height) {
    const auto* board = static_cast<const pxa_board_port_t*>(context);
    if (!board || !board->capture_displayed_rgb565) return PXSYS_STATUS_UNSUPPORTED;
    if (!width || !height || size_t(width) * height > SIZE_MAX / sizeof(uint16_t))
        return PXSYS_STATUS_INVALID_ARGUMENT;
    if (result.exchange(PXSYS_STATUS_PENDING) == PXSYS_STATUS_PENDING)
        return PXSYS_STATUS_BUSY;
    pxa_board_display_state_t display = {};
    if (!pxa_board_display_get_state(&display)) {
        result.store(PXSYS_STATUS_UNAVAILABLE);
        return PXSYS_STATUS_UNAVAILABLE;
    }
    auto* job = new (std::nothrow) CaptureJob{board, width, height, display.rotation};
    if (!job || xTaskCreate(CaptureAndSave, "screenshot", kScreenshotStackBytes, job, 2, nullptr) != pdPASS) {
        delete job;
        result.store(PXSYS_STATUS_NO_MEMORY);
        return PXSYS_STATUS_NO_MEMORY;
    }
    return PXSYS_STATUS_PENDING;
}

pxsys_status_t pxa_screenshot_result(void*) {
    return result.load(std::memory_order_acquire);
}

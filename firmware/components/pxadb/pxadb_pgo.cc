#include "pxadb_pgo.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <esp_rom_crc.h>
#include <mbedtls/base64.h>
#include <sdkconfig.h>

#if CONFIG_IDF_TARGET_ESP32S3 && CONFIG_LIBC_PICOLIBC
#include <cerrno>
#include <sys/mman.h>

extern "C" __attribute__((weak)) void* mmap(void*, size_t, int, int, int, off_t) {
    errno = ENOSYS;
    return MAP_FAILED;
}
#endif

extern "C" {
#include <gcov.h>
extern const gcov_info* const _pxa_gcov_start[];
extern const gcov_info* const _pxa_gcov_end[];
}

namespace pxadb {
namespace {
struct Stream {
    unsigned long sequence;
    ProfileSender send;
    uint8_t buffer[384];
    unsigned used;
    unsigned offset;
    uint32_t crc;
    bool valid;

    void flush() {
        if (!valid || !used) return;
        char payload[544];
        const int prefix = std::snprintf(payload, sizeof(payload), "%u\t", offset);
        size_t size = 0;
        valid = prefix > 0 && prefix < 16 &&
            mbedtls_base64_encode(reinterpret_cast<unsigned char*>(payload + prefix),
                                  sizeof(payload) - prefix, &size, buffer, used) == 0 &&
            send(sequence, "DATA", payload);
        crc = esp_rom_crc32_le(crc, buffer, used);
        offset += used;
        used = 0;
    }
};

void filename(const char* path, void* context) {
    auto& stream = *static_cast<Stream*>(context);
    const char* separator = path ? std::strrchr(path, '#') : nullptr;
    stream.valid = separator && stream.send(stream.sequence, "META", separator + 1);
}

void write_bytes(const void* data, unsigned length, void* context) {
    auto& stream = *static_cast<Stream*>(context);
    const auto* bytes = static_cast<const uint8_t*>(data);
    while (stream.valid && length) {
        const unsigned count = std::min<unsigned>(length, sizeof(stream.buffer) - stream.used);
        std::memcpy(stream.buffer + stream.used, bytes, count);
        bytes += count;
        stream.used += count;
        length -= count;
        if (stream.used == sizeof(stream.buffer)) stream.flush();
    }
}
}

void SendRenderProfile(unsigned long sequence, ProfileSender send) {
    unsigned files = 0;
    for (auto entry = _pxa_gcov_start; entry != _pxa_gcov_end; ++entry) {
        Stream stream{sequence, send};
        __gcov_info_to_gcda(*entry, filename, write_bytes,
                            [](unsigned, void*) -> void* { return nullptr; }, &stream);
        stream.flush();
        if (!stream.valid || !stream.offset) {
            send(sequence, "ERR", "pgo_export_failed");
            return;
        }
        char footer[48];
        std::snprintf(footer, sizeof(footer), "%u\t%08x", stream.offset, unsigned(stream.crc));
        if (!send(sequence, "FILEEND", footer)) return;
        ++files;
    }
    send(sequence, files ? "OK" : "ERR", files ? "gcda" : "pgo_empty");
}
}

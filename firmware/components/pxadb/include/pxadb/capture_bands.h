#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace pxadb {

struct Rgb565Bands {
    uint16_t* const* pixels;
    size_t count;
    size_t rows_per_band;
    uint16_t width;
    uint16_t height;

    bool valid() const {
        if (!pixels || !rows_per_band || !width || !height || rows_per_band > height ||
            size_t(width) * height > SIZE_MAX / sizeof(uint16_t) ||
            count != 1 + (height - 1) / rows_per_band) return false;
        for (size_t index = 0; index < count; ++index)
            if (!pixels[index]) return false;
        return true;
    }

    size_t rows(size_t index) const {
        return std::min(rows_per_band, height - index * rows_per_band);
    }

    void copy_from(const void* source) const {
        const auto* input = static_cast<const uint8_t*>(source);
        for (size_t index = 0; index < count; ++index) {
            const size_t bytes = rows(index) * width * sizeof(uint16_t);
            std::memcpy(pixels[index], input, bytes);
            input += bytes;
        }
    }
};

struct CaptureBytes {
    const uint8_t* data;
    size_t size;
    const Rgb565Bands* bands = nullptr;

    bool valid() const {
        if (!bands) return data && size;
        return bands->valid() && size == size_t(bands->width) * bands->height * sizeof(uint16_t);
    }

    CaptureBytes chunk(size_t offset, size_t limit) const {
        if (offset >= size) return {};
        const size_t bytes = std::min(limit, size - offset);
        if (!bands) return {data + offset, bytes};
        const size_t stride = bands->rows_per_band * bands->width * sizeof(uint16_t);
        const size_t local = offset % stride;
        const auto* base = reinterpret_cast<const uint8_t*>(bands->pixels[offset / stride]);
        return {base + local, std::min(bytes, stride - local)};
    }
};

}

#include <pxadb/capture_bands.h>

#include <array>
#include <cassert>
#include <vector>

int main() {
    constexpr uint16_t side = 412;
    constexpr size_t rows = 16;
    constexpr size_t count = (side + rows - 1) / rows;
    std::vector<uint16_t> screen(side * side);
    for (size_t index = 0; index < screen.size(); ++index)
        screen[index] = static_cast<uint16_t>(index * 131 + 17);

    std::array<std::vector<uint16_t>, count> storage;
    std::array<uint16_t*, count> parts{};
    pxadb::Rgb565Bands bands{parts.data(), count, rows, side, side};
    assert(!bands.valid());
    assert(bands.rows(count - 1) == 12);
    for (size_t index = 0; index < count; ++index) {
        storage[index].resize(bands.rows(index) * side);
        parts[index] = storage[index].data();
    }
    assert(bands.valid());
    bands.copy_from(screen.data());
    const auto* data = reinterpret_cast<const uint8_t*>(screen.data());
    const size_t size = screen.size() * sizeof(uint16_t);
    const pxadb::CaptureBytes raw{data, size}, split{nullptr, size, &bands};
    for (const auto& capture : {raw, split}) {
        assert(capture.valid());
        for (size_t limit : {257u, 4096u, 65536u}) {
            for (size_t offset = 0; offset < size;) {
                const auto slice = capture.chunk(offset, limit);
                assert(slice.valid() && slice.size <= limit && slice.size <= size - offset);
                assert(std::memcmp(slice.data, data + offset, slice.size) == 0);
                offset += slice.size;
            }
        }
        assert(!capture.chunk(size, 1).valid());
        assert(!capture.chunk(0, 0).valid());
    }
    auto invalid = split;
    --invalid.size;
    assert(!invalid.valid());
    --bands.count;
    assert(!split.valid());
    ++bands.count;
    bands.rows_per_band = 0;
    assert(!split.valid());
    bands.rows_per_band = rows;
    bands.width = 0;
    assert(!split.valid());
}

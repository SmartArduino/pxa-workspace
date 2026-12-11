#pragma once

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>

// RGB565 tiles start on 64-byte cache lines. Tracking them independently
// keeps two distant UI updates from turning into a full-width copy.
template <int Width, int Height>
class KorvoFrameDamage {
public:
    static constexpr int kTileWidth = 32;
    static constexpr int kTileHeight = 8;
    static_assert(Width > 0 && Width % kTileWidth == 0 && Width / kTileWidth < 32);
    static_assert(Height > 0 && Height % kTileHeight == 0);

    struct Area {
        int x1;
        int y1;
        int x2;
        int y2;
    };

    void Fill() { rows_.fill((uint32_t{1} << (Width / kTileWidth)) - 1); }

    void Include(Area area) {
        if (area.x1 > area.x2 || area.y1 > area.y2) return;
        const uint32_t bits = Span(area.x1 / kTileWidth, area.x2 / kTileWidth + 1);
        for (int row = area.y1 / kTileHeight; row <= area.y2 / kTileHeight; ++row)
            rows_[row] |= bits;
    }

    void Include(const KorvoFrameDamage& other) {
        for (std::size_t row = 0; row < rows_.size(); ++row)
            rows_[row] |= other.rows_[row];
    }

    // Only complete tiles can be left stale until LVGL redraws them.
    void ExcludeCovered(Area area) {
        const int first = (area.x1 + kTileWidth - 1) / kTileWidth;
        const int end = (area.x2 + 1) / kTileWidth;
        if (first >= end) return;
        const uint32_t bits = Span(first, end);
        for (int row = (area.y1 + kTileHeight - 1) / kTileHeight;
             row < (area.y2 + 1) / kTileHeight; ++row)
            rows_[row] &= ~bits;
    }

    template <typename Copy>
    void ForEachArea(Copy copy) const {
        for (int row = 0; row < static_cast<int>(rows_.size());) {
            const int top = row++;
            uint32_t bits = rows_[top];
            while (row < static_cast<int>(rows_.size()) && rows_[row] == bits)
                ++row;
            while (bits) {
                const int left = std::countr_zero(bits);
                const int end = left + std::countr_one(bits >> left);
                copy(Area{left * kTileWidth, top * kTileHeight,
                          end * kTileWidth - 1, row * kTileHeight - 1});
                bits &= ~Span(left, end);
            }
        }
    }

private:
    static uint32_t Span(int first, int end) {
        return ((uint32_t{1} << end) - 1) ^ ((uint32_t{1} << first) - 1);
    }

    std::array<uint32_t, Height / kTileHeight> rows_{};
};

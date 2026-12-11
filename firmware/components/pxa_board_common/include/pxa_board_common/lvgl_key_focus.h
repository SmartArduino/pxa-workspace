#pragma once

#include <cstdint>
#include <cstdlib>
#include <tuple>
#include <lvgl.h>

namespace pxa_board_common {

using DirectionalFocusRank = std::tuple<bool, bool, int64_t>;

inline bool RankDirectionalFocus(const lv_area_t& from, const lv_area_t& to,
                                 uint32_t key, bool same_scroll, DirectionalFocusRank& rank) {
    const int64_t dx = int64_t(to.x1) + to.x2 - from.x1 - from.x2;
    const int64_t dy = int64_t(to.y1) + to.y2 - from.y1 - from.y2;
    if ((key == LV_KEY_LEFT && dx >= 0) || (key == LV_KEY_RIGHT && dx <= 0) ||
        (key == LV_KEY_UP && dy >= 0) || (key == LV_KEY_DOWN && dy <= 0)) return false;

    const bool horizontal = key == LV_KEY_LEFT || key == LV_KEY_RIGHT;
    const bool aligned = horizontal ? to.y1 <= from.y2 && to.y2 >= from.y1
                                    : to.x1 <= from.x2 && to.x2 >= from.x1;
    const int64_t along = std::abs(horizontal ? dx : dy);
    const int64_t across = std::abs(horizontal ? dy : dx);
    // Vertical navigation continues a scroll list before leaving it. Across
    // the screen, an aligned control can belong to a different scroll area.
    rank = {!horizontal && !same_scroll, !aligned, along + 4 * across};
    return true;
}

}

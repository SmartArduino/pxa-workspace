#pragma once

#include <algorithm>
#include <cstdint>

namespace pxa_board_common {

class KeyCursorMotion {
public:
    void Reset() {
        fraction_x_ = fraction_y_ = 0;
    }

    void Move(int& x, int& y, int width, int height, int dx, int dy, uint32_t elapsed_ms) {
        // 1024 units per pixel, 256 units per millisecond. Use 1/sqrt(2)
        // per axis on a diagonal so the cursor travels at the same speed.
        const int units = int(std::min(elapsed_ms, uint32_t{40})) * (dx && dy ? 181 : 256);
        Advance(x, width - 1, dx, units, fraction_x_);
        Advance(y, height - 1, dy, units, fraction_y_);
    }

private:
    static void Advance(int& position, int limit, int direction, int units, int& fraction) {
        if (direction == 0) {
            fraction = 0;
            return;
        }
        if (fraction * direction < 0) fraction = 0;
        const int movement = fraction + direction * units;
        const int target = position + movement / 1024;
        position = std::clamp(target, 0, limit);
        fraction = position == target ? movement % 1024 : 0;
    }

    int fraction_x_ = 0;
    int fraction_y_ = 0;
};

}

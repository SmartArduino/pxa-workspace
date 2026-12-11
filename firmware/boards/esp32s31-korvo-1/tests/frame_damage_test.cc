#include "esp32s31_korvo_1_frame_damage.h"

#include <array>
#include <cassert>
#include <vector>

namespace {
constexpr int kWidth = 96;
constexpr int kHeight = 24;
using Damage = KorvoFrameDamage<kWidth, kHeight>;
using Area = Damage::Area;
using Frame = std::array<int, kWidth * kHeight>;

template <typename Update>
void ForEachPixel(Area area, Update update) {
    for (int y = area.y1; y <= area.y2; ++y)
        for (int x = area.x1; x <= area.x2; ++x)
            update(y * kWidth + x);
}

void TestSeparatedTiles() {
    Damage damage;
    damage.Include(Area{1, 1, 4, 2});
    damage.Include(Area{95, 23, 95, 23});
    std::vector<Area> repairs;
    damage.ForEachArea([&](Area area) { repairs.push_back(area); });
    assert(repairs.size() == 2);
    assert(repairs[0].x1 == 0 && repairs[0].x2 == 31);
    assert(repairs[0].y1 == 0 && repairs[0].y2 == 7);
    assert(repairs[1].x1 == 64 && repairs[1].x2 == 95);
    assert(repairs[1].y1 == 16 && repairs[1].y2 == 23);

    damage.ExcludeCovered(Area{0, 0, 30, 7});
    damage.ExcludeCovered(Area{64, 16, 95, 23});
    repairs.clear();
    damage.ForEachArea([&](Area area) { repairs.push_back(area); });
    assert(repairs.size() == 1 && repairs[0].x1 == 0);
}

void TestRotatingFrames() {
    std::array<Frame, 3> frames{};
    std::array<Damage, 3> stale{};
    frames[1].fill(-1);
    frames[2].fill(-1);
    stale[1].Fill();
    stale[2].Fill();
    Frame expected = frames[0];
    size_t latest = 0;
    const std::array<std::array<Area, 2>, 6> updates{{
        {{{0, 0, 31, 7}, {64, 20, 95, 23}}},
        {{{30, 4, 48, 8}, {95, 0, 95, 0}}},
        {{{0, 8, 95, 15}, {63, 0, 65, 3}}},
        {{{0, 0, 95, 23}, {10, 15, 80, 22}}},
        {{{5, 5, 8, 8}, {80, 5, 90, 8}}},
        {{{9, 2, 32, 8}, {10, 10, 12, 20}}},
    }};
    int version = 0;
    for (const auto& areas : updates) {
        const size_t target = (latest + 1) % frames.size();
        Damage missing = stale[target];
        Damage changed;
        for (Area area : areas) {
            missing.ExcludeCovered(area);
            changed.Include(area);
        }
        missing.ForEachArea([&](Area area) {
            ForEachPixel(area, [&](int i) { frames[target][i] = frames[latest][i]; });
        });
        for (Area area : areas) {
            ++version;
            ForEachPixel(area, [&](int i) { expected[i] = frames[target][i] = version + i; });
        }
        assert(frames[target] == expected);
        for (size_t i = 0; i < frames.size(); ++i) {
            if (i == target) stale[i] = {};
            else stale[i].Include(changed);
        }
        latest = target;
    }
}
}  // namespace

int main() {
    TestSeparatedTiles();
    TestRotatingFrames();
}

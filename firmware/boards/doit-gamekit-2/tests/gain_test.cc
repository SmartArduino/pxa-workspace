#include "doit_gamekit_2_gain.h"
#include <algorithm>
#include <array>
#include <cassert>
#include <limits>

using doit_gamekit_2::SpeakerGain;

int main() {
    static_assert(SpeakerGain::Target(0) == 0);
    static_assert(SpeakerGain::Target(50) == 8192);
    static_assert(SpeakerGain::Target(100) == 32768);
    static_assert(SpeakerGain::Target(255) == 32768);
    for (unsigned i = 1; i <= 100; ++i)
        assert(SpeakerGain::Target(i) > SpeakerGain::Target(i - 1));

    std::array<int16_t, 320> mono;
    std::array<int16_t, 640> out, split;
    mono.fill(30000);
    SpeakerGain gain, fragmented;
    gain.Render(mono.data(), out.data(), 320, 100);
    fragmented.Render(mono.data(), split.data(), 37, 100);
    fragmented.Render(mono.data() + 37, split.data() + 74, 283, 100);
    assert(split == out);
    int previous = 0;
    for (unsigned i = 0; i < mono.size(); ++i) {
        assert(out[2*i] == out[2*i+1]);
        assert(out[2*i] >= previous && out[2*i] - previous <= 118);
        previous = out[2*i];
    }
    assert(out[510] == 30000 && out.back() == 30000);

    // Drag back before a ramp finishes. Restart from the actual current gain.
    gain.Render(mono.data(), out.data(), 64, 0);
    assert(out[126] == 22500);
    gain.Render(mono.data(), out.data(), 320, 100);
    assert(out[0] > 22500 && out[0] <= 22530 && out.back() == 30000);
    mono[318] = std::numeric_limits<int16_t>::min();
    mono[319] = std::numeric_limits<int16_t>::max();
    gain.Render(mono.data(), out.data(), 320, 100);
    assert(out[636] == -32768 && out[638] == 32767);
    mono[318] = -30002;
    mono[319] = 30002;
    gain.Render(mono.data(), out.data(), 320, 50);
    assert(out[636] == -7501 && out[638] == 7501);
    gain.Render(mono.data(), out.data(), 320, 0);
    assert(std::all_of(out.begin()+510, out.end(), [](int16_t v){ return v == 0; }));
}

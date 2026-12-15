#pragma once

#include <cstddef>
#include <cstdint>

namespace doit_gamekit_2 {

// Single-writer software gain for the MAX98357A. The slider controls
// perceived loudness, so the amplitude curve is deliberately quadratic.
class SpeakerGain {
public:
    static constexpr int32_t Target(unsigned percent) {
        return percent >= 100 ? 32768 :
            static_cast<int32_t>((percent * percent * 32768u + 5000u) / 10000u);
    }

    void Render(const int16_t* mono, int16_t* stereo, size_t frames, unsigned percent) {
        const int32_t target = Target(percent);
        if (target != target_) {
            start_ = current_;
            target_ = target;
            elapsed_ = 0;
        }
        for (size_t i = 0; i < frames; ++i) {
            // 256 samples = 5.33 ms at 48 kHz. Preserve progress across writes.
            if (elapsed_ < kRamp)
                current_ = start_ + (target_ - start_) * ++elapsed_ / kRamp;
            const int32_t product = int32_t(mono[i]) * current_;
            // Symmetric rounding keeps quiet signals free of a DC bias.
            const auto sample = static_cast<int16_t>(
                (product + (product < 0 ? -16384 : 16384)) / 32768);
            stereo[2 * i] = stereo[2 * i + 1] = sample;
        }
    }

private:
    static constexpr int32_t kRamp = 256;
    int32_t current_ = 0, start_ = 0, target_ = 0, elapsed_ = kRamp;
};

} // namespace doit_gamekit_2

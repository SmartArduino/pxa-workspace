#pragma once
#include "doit_gamekit_2_gain.h"
#include <atomic>
#include <driver/i2s_std.h>
#include <pxa/pxa_audio_output.h>

class DoitGamekit2Audio {
public:
    bool Initialize();
    void SetVolume(uint8_t percent) { volume_.store(percent > 100 ? 100 : percent); }
    uint8_t volume() const { return volume_.load(); }
private:
    bool InitializeOnAudioCore();
    bool Write(const int16_t* pcm, size_t count);
    PxaAudioOutput output_;
    i2s_chan_handle_t channel_ = nullptr;
    std::atomic<uint8_t> volume_{65};
    // Only the single PxaAudioOutput worker writes this staging buffer.
    static constexpr size_t kFrames = 320;
    static constexpr unsigned kDescriptors = 8;
    doit_gamekit_2::SpeakerGain gain_;
    int64_t last_write_us_ = 0;
    int16_t stereo_[kFrames * 2]{};
};

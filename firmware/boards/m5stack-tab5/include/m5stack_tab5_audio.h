// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <atomic>
#include <driver/i2c_master.h>
#include <driver/i2s_std.h>
#include <esp_codec_dev.h>
#include <pxa/pxa_audio_output.h>
#include <pxa/pxa_audio_capture_input.h>

class Tab5Power;

// ES8388 DAC into the speaker amplifier and headphone jack, ES7210 ADC for
// the two on-board microphones. Both codecs are I2S slaves on one port and
// are controlled over the system I2C bus.
class Tab5Audio {
public:
    bool Initialize(i2c_master_bus_handle_t bus, Tab5Power* power);
    bool SetVolume(uint8_t percent);
    uint8_t volume() const { return volume_.load(); }
private:
    bool Check(int result, const char* operation);
    bool Write(const int16_t*, size_t);
    bool CaptureEnabled(bool);
    int32_t Read(int16_t*, size_t);
    Tab5Power* power_ = nullptr;
    i2s_chan_handle_t tx_ = nullptr, rx_ = nullptr;
    esp_codec_dev_handle_t speaker_ = nullptr, microphone_ = nullptr;
    SemaphoreHandle_t mutex_ = nullptr;
    std::atomic<uint8_t> volume_{60};
    bool output_failed_ = false;
    bool signal_logged_ = false;
    bool amplifier_on_ = false, amplifier_failed_ = false;
    bool capturing_ = false;
    int16_t stereo_[640]{};
    int16_t input_[640]{};
    PxaAudioOutput output_;
    PxaAudioCaptureInput capture_;
};

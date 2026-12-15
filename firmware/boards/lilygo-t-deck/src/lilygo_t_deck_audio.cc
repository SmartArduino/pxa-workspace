// SPDX-License-Identifier: MIT
#include "lilygo_t_deck_audio.h"
#include "lilygo_t_deck_config.h"
#include <algorithm>
#include <esp_log.h>
#include <esp_timer.h>

bool LilygoTDeckAudio::Initialize() {
    i2s_chan_config_t config = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    // Each descriptor carries one mixer block. Four queued blocks cover
    // about 26.7 ms of scheduling jitter while DMA transmits the fifth.
    config.dma_desc_num = kDescriptors;
    config.dma_frame_num = kFrames;
    config.auto_clear = true;
    if (i2s_new_channel(&config, &channel_, nullptr) != ESP_OK) return false;
    const i2s_std_config_t standard = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(lilygo_t_deck::kAudioSampleRate),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(
            I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = GPIO_NUM_NC,
            .bclk = gpio_num_t(lilygo_t_deck::kAudioBclk),
            .ws = gpio_num_t(lilygo_t_deck::kAudioWs),
            .dout = gpio_num_t(lilygo_t_deck::kAudioDout),
            .din = GPIO_NUM_NC,
        },
    };
    if (i2s_channel_init_std_mode(channel_, &standard) != ESP_OK ||
        i2s_channel_enable(channel_) != ESP_OK) return false;
    if (!output_.Initialize([](void* self, const int16_t* pcm, size_t count) {
            return static_cast<LilygoTDeckAudio*>(self)->Write(pcm, count);
        }, this, true, lilygo_t_deck::kAudioSampleRate, true)) return false;
    ESP_LOGI("tdeck_audio", "MAX98357A: 48 kHz, 16-bit stereo slots, software volume");
    return true;
}

bool LilygoTDeckAudio::Write(const int16_t* pcm, size_t count) {
    if (!pcm || !count || !channel_) return false;
    // After an idle period DMA has already played silence. Start from zero
    // instead of replaying the old gain when volume changed while paused.
    constexpr int64_t ring_us =
        1000000LL * kDescriptors * kFrames / lilygo_t_deck::kAudioSampleRate;
    const int64_t now = esp_timer_get_time();
    if (now - last_write_us_ > ring_us) gain_ = {};
    last_write_us_ = now;
    while (count) {
        const size_t chunk = std::min(count, kFrames);
        gain_.Render(pcm, stereo_, chunk, volume());
        const size_t bytes = chunk * 2 * sizeof(int16_t);
        size_t written = 0;
        const auto error = i2s_channel_write(channel_, stereo_, bytes, &written, 100);
        if (error != ESP_OK || written != bytes) return false;
        pcm += chunk;
        count -= chunk;
    }
    return true;
}

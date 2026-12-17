#include "doit_gamekit_2_audio.h"
#include "doit_gamekit_2_config.h"
#include <algorithm>
#include <esp_log.h>
#include <esp_timer.h>

bool DoitGamekit2Audio::Initialize() {
    // GDMA installs its interrupt on the calling core. Align it with the
    // PCM worker instead of the core doing Wi-Fi RX and LCD transfers.
#if defined(CONFIG_PXA_AUDIO_OUTPUT_TASK_AFFINITY) && CONFIG_PXA_AUDIO_OUTPUT_TASK_AFFINITY >= 0 && !CONFIG_FREERTOS_UNICORE
    constexpr int core = CONFIG_PXA_AUDIO_OUTPUT_TASK_AFFINITY;
    if (xPortGetCoreID() != core) {
        struct Boot {
            DoitGamekit2Audio* audio;
            std::atomic<int> result{0};
        } boot{this};
        const auto initialize = [](void* context) {
            auto* state = static_cast<Boot*>(context);
            const bool ready = state->audio->InitializeOnAudioCore();
            // The waiting task owns state. This must be its final access.
            state->result.store(ready ? 1 : -1, std::memory_order_release);
            vTaskDelete(nullptr);
        };
        if (xTaskCreatePinnedToCore(initialize, "i2s_init", 6144, &boot, 6, nullptr, core) == pdPASS) {
            int result;
            while (!(result = boot.result.load(std::memory_order_acquire))) vTaskDelay(1);
            return result > 0;
        }
        ESP_LOGW("doit_audio", "Using caller core for I2S initialization");
    }
#endif
    return InitializeOnAudioCore();
}

bool DoitGamekit2Audio::InitializeOnAudioCore() {
    i2s_chan_config_t config = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    // One 6.67 ms block per descriptor. Seven blocks can be queued
    // while the eighth plays. The driver clock still paces the mixer.
    config.dma_desc_num = kDescriptors;
    config.dma_frame_num = kFrames;
    config.auto_clear = true;
    if (i2s_new_channel(&config, &channel_, nullptr) != ESP_OK) return false;
    i2s_std_config_t standard = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(doit_gamekit_2::kAudioSampleRate),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(
            I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = GPIO_NUM_NC,
            .bclk = gpio_num_t(doit_gamekit_2::kAudioBclk),
            .ws = gpio_num_t(doit_gamekit_2::kAudioWs),
            .dout = gpio_num_t(doit_gamekit_2::kAudioDout),
            .din = GPIO_NUM_NC,
        },
    };
    // Prefer an integer divider for the 12.288 MHz master clock. The S31
    // default 40 MHz crystal needs a fractional divider at 48 kHz.
    standard.clk_cfg.clk_src = I2S_CLK_SRC_APLL;
    if (i2s_channel_init_std_mode(channel_, &standard) != ESP_OK) {
        ESP_LOGW("doit_audio", "APLL initialization failed, using the default I2S clock");
        standard.clk_cfg.clk_src = I2S_CLK_SRC_DEFAULT;
        if (i2s_channel_init_std_mode(channel_, &standard) != ESP_OK) return false;
    }
    if (i2s_channel_enable(channel_) != ESP_OK) return false;
    // Let brief mixer work preempt rendering and video reconstruction.
    // I2S blocks on a full ring, and the mixer sleeps without active audio.
    constexpr unsigned output_priority = 18;
    if (!output_.Initialize([](void* self, const int16_t* pcm, size_t count) {
            return static_cast<DoitGamekit2Audio*>(self)->Write(pcm, count);
        }, this, true, doit_gamekit_2::kAudioSampleRate, true, output_priority)) return false;
    ESP_LOGI("doit_audio", "MAX98357A: 48 kHz, 16-bit stereo slots, software volume, clock=%s",
             standard.clk_cfg.clk_src == I2S_CLK_SRC_APLL ? "APLL" : "default");
    return true;
}

bool DoitGamekit2Audio::Write(const int16_t* pcm, size_t count) {
    if (!pcm || !count || !channel_) return false;
    // After an idle period DMA has already played silence. Start from zero
    // instead of replaying the old gain when volume changed while paused.
    constexpr int64_t ring_us =
        1000000LL * kDescriptors * kFrames / doit_gamekit_2::kAudioSampleRate;
    const int64_t now = esp_timer_get_time();
    // A late write during continuous playback must not restart the gain ramp.
    if (output_.resuming() && now - last_write_us_ > ring_us) gain_ = {};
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

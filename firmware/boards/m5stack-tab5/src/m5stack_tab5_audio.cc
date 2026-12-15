// SPDX-License-Identifier: Apache-2.0
#include "m5stack_tab5_audio.h"
#include "m5stack_tab5_pins.h"
#include "m5stack_tab5_power.h"
#include <algorithm>
#include <driver/gpio.h>
#include <esp_codec_dev_defaults.h>
#include <es7210_adc.h>
#include <es8388_codec.h>
#include <esp_log.h>

namespace {
constexpr char kTag[] = "tab5_audio";
constexpr esp_codec_dev_sample_info_t kFormat = {
    .bits_per_sample = 16, .channel = 2, .channel_mask = 0, .sample_rate = 16000, .mclk_multiple = 0};
}

bool Tab5Audio::Check(int result, const char* operation) {
    if (result == ESP_OK) return true;
    ESP_LOGE(kTag, "%s failed: code=%d", operation, result);
    return false;
}

bool Tab5Audio::Initialize(i2c_master_bus_handle_t bus, Tab5Power* power) {
    power_ = power;
    mutex_ = xSemaphoreCreateMutex();
    if (!Check(mutex_ ? ESP_OK : ESP_ERR_NO_MEM, "control mutex")) return false;
    i2s_chan_config_t channels = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    channels.dma_desc_num = 3; channels.dma_frame_num = 320; channels.auto_clear = true;
    if (!Check(i2s_new_channel(&channels, &tx_, &rx_), "I2S channels")) return false;
    // MCLK is 256 x 16 kHz. Both codecs derive their clocks from it.
    const i2s_std_config_t standard = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(16000),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {.mclk = gpio_num_t(PXA_TAB5_AUDIO_MCLK_GPIO),
            .bclk = gpio_num_t(PXA_TAB5_AUDIO_BCLK_GPIO), .ws = gpio_num_t(PXA_TAB5_AUDIO_WS_GPIO),
            .dout = gpio_num_t(PXA_TAB5_AUDIO_DOUT_GPIO), .din = gpio_num_t(PXA_TAB5_AUDIO_DIN_GPIO)},
    };
    if (!Check(i2s_channel_init_std_mode(tx_, &standard), "I2S TX format") ||
        !Check(i2s_channel_init_std_mode(rx_, &standard), "I2S RX format")) return false;
    audio_codec_i2s_cfg_t data_config = {.port = I2S_NUM_0, .rx_handle = rx_, .tx_handle = tx_};
    const auto* data = audio_codec_new_i2s_data(&data_config);

    audio_codec_i2c_cfg_t dac_control = {.port = I2C_NUM_0,
        .addr = ES8388_CODEC_DEFAULT_ADDR, .bus_handle = bus};
    es8388_codec_cfg_t dac{};
    dac.ctrl_if = audio_codec_new_i2c_ctrl(&dac_control);
    dac.gpio_if = audio_codec_new_gpio();
    dac.codec_mode = ESP_CODEC_DEV_WORK_MODE_DAC;
    dac.master_mode = false;
    dac.pa_pin = GPIO_NUM_NC; // The amplifier enable is on the IO expander.
    dac.hw_gain = {.pa_voltage = 5.0f, .codec_dac_voltage = 3.3f, .pa_gain = 0.0f};
    if (!Check(data && dac.ctrl_if && dac.gpio_if ? ESP_OK : ESP_ERR_NO_MEM,
               "codec interfaces")) return false;
    const auto* dac_interface = es8388_codec_new(&dac);
    if (!Check(dac_interface ? ESP_OK : ESP_FAIL, "ES8388 control")) return false;
    esp_codec_dev_cfg_t speaker = {.dev_type = ESP_CODEC_DEV_TYPE_OUT,
        .codec_if = dac_interface, .data_if = data};
    speaker_ = esp_codec_dev_new(&speaker);
    auto format = kFormat;
    if (!Check(speaker_ ? ESP_OK : ESP_ERR_NO_MEM, "speaker device") ||
        !Check(esp_codec_dev_open(speaker_, &format), "speaker open") || !SetVolume(volume()) ||
        !Check(esp_codec_dev_set_out_mute(speaker_, false), "DAC unmute")) return false;
    if (!output_.Initialize([](void* c, const int16_t* pcm, size_t n) {
            return static_cast<Tab5Audio*>(c)->Write(pcm, n);
        }, this, true)) return false;

    // Two microphones keep the ADC in plain I2S mode: MIC1 in the left slot,
    // MIC2 in the right. Selecting three or four switches it to TDM.
    // The microphone is optional: playback works without it.
    audio_codec_i2c_cfg_t adc_control = {.port = I2C_NUM_0,
        .addr = ES7210_CODEC_DEFAULT_ADDR, .bus_handle = bus};
    es7210_codec_cfg_t adc{};
    adc.ctrl_if = audio_codec_new_i2c_ctrl(&adc_control);
    adc.mic_selected = ES7210_SEL_MIC1 | ES7210_SEL_MIC2;
    const auto* adc_interface = adc.ctrl_if ? es7210_codec_new(&adc) : nullptr;
    if (adc_interface) {
        esp_codec_dev_cfg_t microphone = {.dev_type = ESP_CODEC_DEV_TYPE_IN,
            .codec_if = adc_interface, .data_if = data};
        microphone_ = esp_codec_dev_new(&microphone);
    }
    // The ADC and its I2S receiver stay closed until a permitted microphone
    // resource is opened.
    if (!microphone_ || !capture_.Initialize([](void* c, bool on) {
            return static_cast<Tab5Audio*>(c)->CaptureEnabled(on);
        }, [](void* c, int16_t* pcm, size_t n) {
            return static_cast<Tab5Audio*>(c)->Read(pcm, n);
        }, this)) {
        ESP_LOGW(kTag, "ES7210 microphones unavailable; playback only");
        ESP_LOGI(kTag, "ES8388 speaker: 16 kHz");
        return true;
    }
    ESP_LOGI(kTag, "ES8388 speaker and permission-controlled ES7210 microphones: 16 kHz");
    return true;
}

bool Tab5Audio::SetVolume(uint8_t percent) {
    if (!speaker_ || !mutex_) return false;
    percent = std::min<uint8_t>(percent, 100);
    xSemaphoreTake(mutex_, portMAX_DELAY);
    const bool ok = Check(esp_codec_dev_set_out_vol(speaker_, percent), "DAC volume");
    xSemaphoreGive(mutex_);
    if (ok) volume_.store(percent);
    return ok;
}
bool Tab5Audio::Write(const int16_t* pcm, size_t n) {
    if (!pcm || !n || n > 320) return false;
    unsigned peak = 0;
    if (!signal_logged_ || !amplifier_on_) for (size_t i = 0; i < n; ++i)
        peak = std::max(peak, unsigned(pcm[i] < 0 ? -int32_t(pcm[i]) : pcm[i]));
    // The 5 V amplifier stays off through startup and until the first sound,
    // so that enabling it cannot load the supply while the display starts.
    if (peak && !amplifier_on_) {
        amplifier_on_ = power_ && power_->SetSpeaker(true);
        if (!amplifier_on_ && !amplifier_failed_) ESP_LOGW(kTag, "Speaker amplifier enable failed");
        amplifier_failed_ = !amplifier_on_;
    }
    for (size_t i = 0; i < n; ++i) stereo_[2*i] = stereo_[2*i+1] = pcm[i];
    size_t written = 0;
    const auto result = i2s_channel_write(tx_, stereo_, n * 4, &written, 100);
    const bool ok = result == ESP_OK && written == n * 4;
    if (!ok && !output_failed_)
        ESP_LOGE(kTag, "I2S output failed: code=%d bytes=%u/%u",
            result, unsigned(written), unsigned(n * 4));
    else if (ok && output_failed_) ESP_LOGI(kTag, "I2S output recovered");
    output_failed_ = !ok;
    if (ok && peak && !signal_logged_) {
        signal_logged_ = true;
        ESP_LOGI(kTag, "PCM output active: samples=%u peak=%u volume=%u%%",
            unsigned(n), peak, unsigned(volume()));
    }
    return ok;
}
bool Tab5Audio::CaptureEnabled(bool on) {
    xSemaphoreTake(mutex_, portMAX_DELAY);
    int result = ESP_OK;
    if (on && !capturing_) {
        auto format = kFormat;
        result = esp_codec_dev_open(microphone_, &format);
        if (result == ESP_OK) {
            capturing_ = true;
            result = esp_codec_dev_set_in_gain(microphone_, 30.0f);
        }
    } else if (!on && capturing_) {
        result = esp_codec_dev_close(microphone_);
        capturing_ = false;
    }
    xSemaphoreGive(mutex_);
    return Check(result, on ? "microphone start" : "microphone stop");
}
int32_t Tab5Audio::Read(int16_t* pcm, size_t n) {
    if (!pcm || !n || n > 320) return PXA_STATUS_INVALID_ARGUMENT;
    size_t bytes = 0;
    const auto result = i2s_channel_read(rx_, input_, n * 4, &bytes, 40);
    if ((result != ESP_OK && result != ESP_ERR_TIMEOUT) || bytes > n*4 || bytes%4)
        return PXA_STATUS_IO_ERROR;
    for (size_t i = 0; i < bytes/4; ++i) pcm[i] = input_[2*i];
    return bytes ? int32_t(bytes/4) : PXA_STATUS_WOULD_BLOCK;
}

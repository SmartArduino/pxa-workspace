#pragma once
// SPDX-License-Identifier: MIT

#include <atomic>
#include <cstdint>
#include <esp_adc/adc_cali.h>
#include <esp_adc/adc_oneshot.h>

// Single-cell voltage estimate, not a coulomb counter. The board has no fuel
// gauge and no charger status line, so charging cannot be reported. Only the
// battery worker touches ADC state; the UI reads an atomic cached snapshot.
class LilygoTDeckBattery {
public:
    struct Snapshot {
        bool valid;
        uint8_t percent;
        uint16_t voltage_mv;
    };

    ~LilygoTDeckBattery();
    bool Initialize(uint32_t upper_kohm, uint32_t lower_kohm,
                    uint32_t gain_permille = 1000, int32_t offset_mv = 0);
    void Poll(uint32_t now_ms);
    Snapshot Get() const;

private:
    void Release();
    adc_oneshot_unit_handle_t adc_ = nullptr;
    adc_cali_handle_t calibration_ = nullptr;
    adc_channel_t channel_ = ADC_CHANNEL_3;
    uint32_t upper_kohm_ = 100, lower_kohm_ = 100;
    uint32_t gain_permille_ = 1000;
    int32_t offset_mv_ = 0;
    uint32_t last_valid_ms_ = 0;
    int filtered_mv_ = 0;
    bool sample_failed_ = false, out_of_range_ = false;
    std::atomic<uint32_t> cached_{0};
};

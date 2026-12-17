#pragma once
#include <cstddef>
#include <cstdint>
#include <driver/spi_master.h>
#include "doit_gamekit_2_rotation.h"

class DoitGamekit2Panel {
public:
    bool Initialize();
    esp_err_t DisplayOn();
    bool Recover();
    bool CheckStatus();
    bool pending() const { return active_->pending; }
    // Draw borrows the board's aligned PSRAM output through DMA completion.
    // After a timeout even an inactive SPI2 descriptor can still own it.
    bool Retains(const uint16_t* frame) const { return primary_.borrowed == frame; }
    esp_err_t Draw(const uint16_t* native, doit_gamekit_2::NativeWindow window);
private:
    // An unretired DMA transaction owns all three buffers, including the
    // descriptor itself. A fault on SPI2 must not alias any SPI3 storage.
    struct Bus {
        spi_device_handle_t io = nullptr;
        spi_transaction_t transfer{};
        uint8_t parameters[16]{};
        uint16_t* staging = nullptr;
        const uint16_t* borrowed = nullptr;
        size_t rows = 0;
        bool pending = false;
        bool direct = false;
    };
    static bool Open(Bus& bus, spi_host_device_t host, bool direct);
    static esp_err_t Finish(Bus& bus, uint32_t wait_ms);
    bool Configure();
    esp_err_t Transfer(bool data, const void* bytes, size_t length, bool read, bool color);
    esp_err_t Command(uint8_t command, const void* data = nullptr, size_t length = 0,
                      bool read = false, bool color = false);
    esp_err_t SetWindow(doit_gamekit_2::NativeWindow window);
    Bus primary_, spare_;
    Bus* active_ = &primary_;
    bool waited_for_result_ = false;
    doit_gamekit_2::NativeWindow active_window_{};
    bool window_valid_ = false;
};

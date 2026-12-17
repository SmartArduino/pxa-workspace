#include "doit_gamekit_2_panel.h"
#include "doit_gamekit_2_config.h"
#include "doit_gamekit_2_recovery.h"
#include <algorithm>
#include <cstring>
#include <driver/gpio.h>
#include <esp_heap_caps.h>
#include <esp_lcd_panel_commands.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <sdkconfig.h>

namespace {
// game_-console/components/lcd/st7789.c, CL32CK223-18A ST7789V TN sequence.
struct InitCommand { uint8_t command, count, bytes[14]; };
constexpr InitCommand kInitialization[] = {
    {0x3a, 1, {0x05}},
    {0xb0, 2, {0x00, 0xf8}}, // RAMCTRL, little-endian RGB565 in native portrait scan order.
    {0xb2, 5, {0x0c, 0x0c, 0x00, 0x33, 0x33}},
    {0xb7, 1, {0x35}}, {0xbb, 1, {0x28}}, {0xc0, 1, {0x2c}},
    {0xc2, 1, {0x01}}, {0xc3, 1, {0x0b}}, {0xc4, 1, {0x20}},
    {0xc6, 1, {0x0f}}, {0xd0, 2, {0xa4, 0xa1}},
    {0xe0, 14, {0xd0, 0x01, 0x08, 0x0f, 0x11, 0x2a, 0x36,
                0x55, 0x44, 0x3a, 0x0b, 0x06, 0x11, 0x20}},
    {0xe1, 14, {0xd0, 0x02, 0x07, 0x0a, 0x0b, 0x18, 0x34,
                0x43, 0x4a, 0x2b, 0x1b, 0x1c, 0x22, 0x1f}},
};
// SPI2 uses a different, segmented DMA path above the S31's 18-bit
// transfer length. Stay below it, even for a full 240 x 320 refresh.
constexpr size_t kLineBytes = doit_gamekit_2::kNativeWidth * sizeof(uint16_t);
constexpr size_t kDirectRows = 64, kInternalRows = 4;
static_assert(kDirectRows * kLineBytes * 8 < (1u << 18));
#if CONFIG_PXA_DOIT2_LCD_PSRAM_DMA_DIRECT
constexpr bool kDirect = true;
#else
constexpr bool kDirect = false;
#endif
constexpr char kTag[] = "gamekit2_panel";
#if CONFIG_PXA_DOIT2_LCD_BGR
constexpr uint8_t kMadctl = 0x08;
#else
constexpr uint8_t kMadctl = 0;
#endif
}

bool DoitGamekit2Panel::Open(Bus& bus, spi_host_device_t host, bool direct) {
    using namespace doit_gamekit_2;
    const size_t bytes = (direct ? kDirectRows : kInternalRows) * kLineBytes;
    const auto caps = direct ? MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT : MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA;
    auto* staging = static_cast<uint16_t*>(heap_caps_aligned_alloc(64, bytes, caps));
    if (!staging) return false;
    const spi_bus_config_t config = {
        .mosi_io_num = kLcdMosi, .miso_io_num = -1, .sclk_io_num = kLcdClock,
        .quadwp_io_num = -1, .quadhd_io_num = -1, .max_transfer_sz = int(bytes),
    };
    if (spi_bus_initialize(host, &config, SPI_DMA_CH_AUTO) != ESP_OK) {
        heap_caps_free(staging);
        return false;
    }
    const spi_device_interface_config_t device = {
        .mode = 0, .clock_speed_hz = CONFIG_PXA_DOIT2_LCD_CLOCK_HZ,
        .spics_io_num = -1, .flags = SPI_DEVICE_HALFDUPLEX | SPI_DEVICE_3WIRE,
        .queue_size = 1,
    };
    spi_device_handle_t io = nullptr;
    size_t capacity = 0;
    if (spi_bus_add_device(host, &device, &io) != ESP_OK ||
        spi_bus_get_max_transaction_len(host, &capacity) != ESP_OK || capacity < kLineBytes) {
        if (io) spi_bus_remove_device(io);
        spi_bus_free(host);
        heap_caps_free(staging);
        return false;
    }
    bus.io = io;
    bus.staging = staging;
    bus.rows = std::min(bytes, capacity) / kLineBytes;
    bus.direct = direct;
    ESP_LOGI(kTag, "LCD DMA: SPI%d direct_psram=%d chunk=%u rows=%u",
             host == SPI2_HOST ? 2 : 3, direct, unsigned(bus.rows * kLineBytes), unsigned(bus.rows));
    return true;
}

bool DoitGamekit2Panel::Initialize() {
    using namespace doit_gamekit_2;
    if (!Open(primary_, SPI2_HOST, kDirect)) return false;
    const gpio_config_t reset = {
        .pin_bit_mask = (1ULL << kLcdReset) | (1ULL << kLcdCs) | (1ULL << kLcdDc), .mode = GPIO_MODE_OUTPUT,
    };
    if (gpio_config(&reset) != ESP_OK) return false;
    gpio_set_level(gpio_num_t(kLcdCs), 1);
    return Configure();
}

esp_err_t DoitGamekit2Panel::Finish(Bus& bus, uint32_t wait_ms) {
    if (!bus.pending) return ESP_OK;
    spi_transaction_t* retired = nullptr;
    const auto status = spi_device_get_trans_result(bus.io, &retired, pdMS_TO_TICKS(wait_ms));
    // ESP_ERR_INVALID_STATE can also be a dequeued DMA underrun.
    if (retired == &bus.transfer) {
        bus.pending = false;
        bus.borrowed = nullptr;
    }
    return bus.pending ? ESP_ERR_TIMEOUT : status;
}

esp_err_t DoitGamekit2Panel::Transfer(bool data, const void* bytes, size_t length, bool read, bool color) {
    using namespace doit_gamekit_2;
    if (pending()) return ESP_ERR_INVALID_STATE;
    auto& tx = active_->transfer;
    tx = {};
    // The command and dummy-free register read must both use the slow clock.
    tx.override_freq_hz = read ? 4000000 : CONFIG_PXA_DOIT2_LCD_CLOCK_HZ;
    if (data && read) {
        tx.rxlength = 8;
        tx.flags = SPI_TRANS_USE_RXDATA;
    } else {
        tx.length = length * 8;
        if (color) {
            tx.tx_buffer = bytes;
            if (active_->direct) tx.flags = SPI_TRANS_DMA_USE_PSRAM;
        } else {
            if (length > sizeof(active_->parameters)) return ESP_ERR_INVALID_SIZE;
            std::memcpy(active_->parameters, bytes, length);
            tx.tx_buffer = active_->parameters;
        }
    }
    gpio_set_level(gpio_num_t(kLcdDc), data);
    // Use IRQ completion for short commands too. The polling path busy-waits
    // forever on a missing TRANS_DONE and starves the GameKit input task.
    const auto result = spi_device_queue_trans(active_->io, &tx, pdMS_TO_TICKS(50));
    if (result != ESP_OK) return result;
    active_->pending = true;
    return Finish(*active_, 250);
}

esp_err_t DoitGamekit2Panel::Command(uint8_t command, const void* data, size_t length, bool read, bool color) {
    using namespace doit_gamekit_2;
    if (pending()) return ESP_ERR_INVALID_STATE;
    // The bus is dedicated to this panel. Hold CS across both D/C phases.
    gpio_set_level(gpio_num_t(kLcdCs), 0);
    auto result = Transfer(false, &command, 1, read, false);
    if (result == ESP_OK && length) result = Transfer(true, data, length, read, color);
    gpio_set_level(gpio_num_t(kLcdCs), 1);
    if (result != ESP_OK) window_valid_ = false;
    return result;
}

bool DoitGamekit2Panel::Recover() {
    using namespace doit_gamekit_2;
    // Stop the panel accepting more bytes but keep the descriptor and DMA
    // buffer quarantined until the driver returns this exact transaction.
    gpio_set_level(gpio_num_t(kLcdReset), 0);
    (void)Finish(*active_, 250);
    if (pending()) {
        // Give a delayed IRQ one scheduled retry before changing hosts. Never
        // free or reset a bus with outstanding IDF work. SPI3 is otherwise
        // unused on this board and takes over SCLK/MOSI via the GPIO matrix.
        if (!waited_for_result_) {
            waited_for_result_ = true;
            return false;
        }
        if (active_ != &primary_ || !Open(spare_, SPI3_HOST, false)) return false;
        active_ = &spare_;
        ESP_LOGW(kTag, "LCD SPI2 stalled, switching to SPI3 with internal DMA");
    }
    waited_for_result_ = false;
    return Configure() && DisplayOn() == ESP_OK;
}

bool DoitGamekit2Panel::CheckStatus() {
    // Drain a late result without ever remapping the pins back to SPI2.
    if (active_ == &spare_ && primary_.pending) (void)Finish(primary_, 0);
    uint8_t values[3]{};
    for (unsigned i = 0; i < 3; ++i) {
        if (Command(0x0a + i, nullptr, 1, true) != ESP_OK) return false;
        values[i] = active_->transfer.rx_data[0];
    }
    const bool valid = doit_gamekit_2::PanelHealth::Valid(values[0], values[2], values[1], kMadctl);
    static bool logged = false;
    if (!logged) {
        ESP_LOGI(kTag, "LCD readback power=%02x MADCTL=%02x COLMOD=%02x valid=%d",
                 values[0], values[1], values[2], valid);
        logged = true;
    }
    return valid;
}

bool DoitGamekit2Panel::Configure() {
    using namespace doit_gamekit_2;
    window_valid_ = false;
    gpio_set_level(gpio_num_t(kLcdReset), 1);
    vTaskDelay(pdMS_TO_TICKS(20));
    gpio_set_level(gpio_num_t(kLcdReset), 0);
    vTaskDelay(pdMS_TO_TICKS(20));
    gpio_set_level(gpio_num_t(kLcdReset), 1);
    vTaskDelay(pdMS_TO_TICKS(120));
    if (Command(0x01, nullptr, 0) != ESP_OK) return false;
    vTaskDelay(pdMS_TO_TICKS(150));
    if (Command(0x11, nullptr, 0) != ESP_OK) return false;
    vTaskDelay(pdMS_TO_TICKS(120));
    // Keep memory writes in the panel's native scan order. Hardware MV turns
    // a frame boundary into a diagonal seam; orientation belongs to the copier.
    for (const auto& command : kInitialization) {
        if (Command(command.command, command.bytes, command.count) != ESP_OK)
            return false;
        // Preserve reference command ordering, gamma, voltage and pixel format.
        if (command.command == 0x3a && Command(0x36, &kMadctl, 1) != ESP_OK)
            return false;
    }
#if CONFIG_PXA_DOIT2_LCD_INVERT
    constexpr int inversion = 0x21;
#else
    constexpr int inversion = 0x20;
#endif
    if (Command(inversion, nullptr, 0) != ESP_OK ||
        Command(0x13, nullptr, 0) != ESP_OK) return false;
    if (SetWindow({}) != ESP_OK) return false;
    vTaskDelay(pdMS_TO_TICKS(10));
    ESP_LOGI(kTag, "ST7789V TN reference init: COLMOD=0x05 MADCTL=0x%02x, inversion=%s",
             kMadctl, inversion == 0x20 ? "off" : "on");
    return true;
}

esp_err_t DoitGamekit2Panel::DisplayOn() {
    const auto error = Command(0x29, nullptr, 0);
    vTaskDelay(pdMS_TO_TICKS(100));
    return error;
}

esp_err_t DoitGamekit2Panel::SetWindow(doit_gamekit_2::NativeWindow window) {
    if (window_valid_ && window == active_window_) return ESP_OK;
    window_valid_ = false;
    const int x = CONFIG_PXA_DOIT2_LCD_X_GAP + window.x;
    const int y = CONFIG_PXA_DOIT2_LCD_Y_GAP + window.y;
    const int right = x + window.width - 1, bottom = y + window.height - 1;
    const uint8_t columns[] = {uint8_t(x >> 8), uint8_t(x), uint8_t(right >> 8), uint8_t(right)};
    const uint8_t rows[] = {uint8_t(y >> 8), uint8_t(y), uint8_t(bottom >> 8), uint8_t(bottom)};
    const auto column_result = Command(LCD_CMD_CASET, columns, sizeof(columns));
    if (column_result != ESP_OK) return column_result;
    const auto row_result = Command(LCD_CMD_RASET, rows, sizeof(rows));
    if (row_result == ESP_OK) {
        active_window_ = window;
        window_valid_ = true;
    }
    return row_result;
}

esp_err_t DoitGamekit2Panel::Draw(const uint16_t* native, doit_gamekit_2::NativeWindow window) {
    using namespace doit_gamekit_2;
    if (!native || !active_->rows || window.x < 0 || window.y < 0 ||
        window.width <= 0 || window.height <= 0 || window.width > kNativeWidth - window.x ||
        window.height > kNativeHeight - window.y) return ESP_ERR_INVALID_ARG;
    if (pending()) return ESP_ERR_INVALID_STATE;
    const auto window_result = SetWindow(window);
    if (window_result != ESP_OK) return window_result;
    auto* staging = active_->staging;
    const auto* row = native + window.y * kNativeWidth + window.x;
    for (int y = 0; y < window.height;) {
        const int rows = std::min(int(active_->rows), window.height - y);
        const size_t bytes = size_t(rows) * window.width * sizeof(uint16_t);
        const auto* first = row + y * kNativeWidth;
        const uint16_t* pixels = staging;
        // The native output already has panel scan order. Only borrow whole
        // cache lines. Narrow damage and the internal-DMA spare still repack.
        if (active_->direct && window.width == kNativeWidth &&
            !(reinterpret_cast<uintptr_t>(first) % 64) && !(bytes % 64)) {
            pixels = first;
        } else if (window.width == kNativeWidth) {
            std::memcpy(staging, first, bytes);
        } else {
            for (int i = 0; i < rows; ++i)
                std::memcpy(staging + i * window.width, row + (y + i) * kNativeWidth,
                            window.width * sizeof(uint16_t));
        }
        // RAMWRC continues at the next pixel. Never refill this band's storage
        // until the driver has returned the preceding transaction.
        const auto error = Command(y ? LCD_CMD_RAMWRC : LCD_CMD_RAMWR, pixels, bytes, false, true);
        if (pending() && pixels == first && active_->transfer.tx_buffer == first)
            active_->borrowed = native;
        if (error != ESP_OK) return error;
        y += rows;
    }
    return ESP_OK;
}

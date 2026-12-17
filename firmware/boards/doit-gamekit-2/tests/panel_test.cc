#include "doit_gamekit_2_panel.h"
#include <algorithm>
#include <cassert>
#include <driver/gpio.h>
#include <esp_heap_caps.h>
#include <esp_lcd_panel_commands.h>

using namespace doit_gamekit_2;
namespace {
alignas(64) uint16_t dma[kNativeWidth * 64], spare[kNativeWidth * 4];
alignas(64) uint16_t frame[kNativeWidth * kNativeHeight], other[kNativeWidth * kNativeHeight];
uint16_t wire[kNativeWidth * kNativeHeight];
bool expect_borrow = true;
int pins[16], resets, allocations, windows, bands, released;
uint8_t command;
size_t written;
struct Bus {
    size_t capacity;
    spi_transaction_t* owned;
    bool stalled;
} buses[2];
bool underrun, fail_spare;
}
void* heap_caps_aligned_alloc(size_t alignment, size_t size, int caps) {
    assert(alignment == 64);
    ++allocations;
    if (caps == (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)) {
        assert(allocations == 1 && size == sizeof(dma));
        return dma;
    }
    assert(caps == (MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA) && size == sizeof(spare));
    return spare;
}
void heap_caps_free(void* p) { assert(p == spare); ++released; }
esp_err_t spi_bus_initialize(spi_host_device_t id, const spi_bus_config_t* c, int channel) {
    assert(c->mosi_io_num == kLcdMosi && c->sclk_io_num == kLcdClock && channel == SPI_DMA_CH_AUTO);
    if (id == SPI3_HOST && fail_spare) return ESP_ERR_INVALID_STATE;
    buses[id].capacity = c->max_transfer_sz;
    return ESP_OK;
}
esp_err_t spi_bus_add_device(spi_host_device_t id, const spi_device_interface_config_t* c, void** out) {
    assert(c->spics_io_num == -1 && c->queue_size == 1);
    *out = &buses[id];
    return ESP_OK;
}
esp_err_t spi_bus_get_max_transaction_len(spi_host_device_t id, size_t* out) {
    *out = buses[id].capacity;
    return ESP_OK;
}
esp_err_t spi_bus_remove_device(void*) { assert(false); return ESP_ERR_INVALID_STATE; }
esp_err_t spi_bus_free(spi_host_device_t) { assert(false); return ESP_ERR_INVALID_STATE; }
esp_err_t gpio_set_level(int pin, int level) {
    if (pin == kLcdReset && !level) ++resets;
    pins[pin] = level;
    return ESP_OK;
}
esp_err_t spi_device_queue_trans(void* io, spi_transaction_t* tx, uint32_t wait) {
    auto& bus = *static_cast<Bus*>(io);
    assert(!bus.owned && !pins[kLcdCs] && pins[kLcdReset] && wait <= 50);
    bus.owned = tx;
    if (!pins[kLcdDc]) {
        assert(tx->length == 8);
        command = *static_cast<const uint8_t*>(tx->tx_buffer);
        if (command == LCD_CMD_CASET) ++windows;
    } else if (tx->flags & SPI_TRANS_USE_RXDATA) {
        assert(tx->rxlength == 8 && tx->override_freq_hz == 4000000);
        tx->rx_data[0] = command == 0x0a ? 0x9c : command == 0x0b ? 0 : 5;
    } else if (command == LCD_CMD_RAMWR || command == LCD_CMD_RAMWRC) {
        const bool primary = io == &buses[SPI2_HOST];
        if (command == LCD_CMD_RAMWR) { written = 0; bands = 0; }
        assert(tx->tx_buffer == (primary ? (expect_borrow ? frame + written : dma) : spare));
        assert(tx->override_freq_hz == 80000000);
        assert(bool(tx->flags & SPI_TRANS_DMA_USE_PSRAM) == primary);
        assert(tx->length <= bus.capacity * 8 && tx->length < (1u << 18));
        const size_t pixels = tx->length / 16;
        assert(written + pixels <= std::size(wire));
        std::copy_n(static_cast<const uint16_t*>(tx->tx_buffer), pixels, wire + written);
        written += pixels;
        ++bands;
    }
    return ESP_OK;
}
esp_err_t spi_device_get_trans_result(void* io, spi_transaction_t** out, uint32_t wait) {
    auto& bus = *static_cast<Bus*>(io);
    assert(bus.owned && wait <= 250);
    const bool color = bus.owned->length > 128;
    if (color && bus.stalled) return ESP_ERR_TIMEOUT;
    *out = bus.owned;
    bus.owned = nullptr;
    return color && underrun ? ESP_ERR_INVALID_STATE : ESP_OK;
}
int main() {
    DoitGamekit2Panel panel;
    auto& primary = buses[SPI2_HOST];
    assert(panel.Initialize() && panel.DisplayOn() == ESP_OK);
    assert(panel.CheckStatus() && resets == 1 && windows == 1);
    for (size_t i = 0; i < std::size(frame); ++i) frame[i] = uint16_t(i + 123);
    primary.stalled = true;
    assert(panel.Draw(frame, {}) == ESP_ERR_TIMEOUT && panel.pending());
    assert(primary.owned && pins[kLcdCs] && panel.Retains(frame));
    assert(!panel.Retains(other) && primary.owned->tx_buffer == frame);
    assert(!panel.Recover() && panel.pending() && !pins[kLcdReset]);
    assert(panel.Draw(other, {}) != ESP_OK && panel.Retains(frame));
    primary.stalled = false;
    assert(panel.Recover() && !panel.pending() && windows == 2);
    assert(!panel.Retains(frame));
    frame[0] = 789;
    assert(panel.Draw(frame, {}) == ESP_OK && written == std::size(frame) && bands == 5);
    assert(std::equal(std::begin(frame), std::end(frame), wire));
    underrun = true;
    assert(panel.Draw(frame, {}) == ESP_ERR_INVALID_STATE && !panel.pending());
    assert(!panel.Retains(frame));
    underrun = false;
    assert(panel.Recover() && panel.Draw(frame, {}) == ESP_OK && windows == 3);
    expect_borrow = false;
    assert(panel.Draw(frame, {4, 3, 11, 129}) == ESP_OK && windows == 4 && bands == 3);
    assert(written == 11 * 129);
    for (size_t i = 0; i < written; ++i)
        assert(wire[i] == frame[(3 + i / 11) * kNativeWidth + 4 + i % 11]);
    assert(panel.Draw(frame, {4, 319, 10, 2}) == ESP_ERR_INVALID_ARG);
    assert(panel.Draw(frame, {0, 1, kNativeWidth, 2}) == ESP_OK);
    assert(std::equal(wire, wire + 2 * kNativeWidth, frame + kNativeWidth));
    assert(panel.Draw(frame, {0, 0, kNativeWidth, 1}) == ESP_OK);
    assert(std::equal(wire, wire + kNativeWidth, frame));
    expect_borrow = true;
    assert(panel.CheckStatus() && !primary.owned && allocations == 1);

    primary.stalled = true;
    assert(panel.Draw(frame, {}) == ESP_ERR_TIMEOUT && !panel.Recover());
    auto* quarantined = primary.owned;
    fail_spare = true;
    assert(!panel.Recover() && panel.pending() && released == 1);
    fail_spare = false;
    assert(panel.Recover() && !panel.pending());
    other[0] = 456;
    assert(panel.Draw(other, {}) == ESP_OK && bands == 80 && written == std::size(frame));
    assert(std::equal(std::begin(other), std::end(other), wire));
    assert(primary.owned == quarantined && quarantined->tx_buffer == frame && panel.Retains(frame));
    assert(panel.CheckStatus() && primary.owned);
    primary.stalled = false;
    assert(panel.CheckStatus() && !primary.owned && !panel.Retains(frame));
    buses[SPI3_HOST].stalled = true;
    assert(panel.Draw(frame, {}) == ESP_ERR_TIMEOUT);
    assert(!panel.Recover() && !panel.Recover() && panel.pending() && allocations == 3);
    buses[SPI3_HOST].stalled = false;
    assert(panel.Recover() && panel.Draw(frame, {}) == ESP_OK && bands == 80);
}

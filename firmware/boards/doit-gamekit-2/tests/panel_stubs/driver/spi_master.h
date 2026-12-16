#pragma once
#include <cstddef>
#include <cstdint>
using esp_err_t = int;
using spi_device_handle_t = void*;
enum { ESP_OK, ESP_ERR_INVALID_ARG, ESP_ERR_INVALID_STATE, ESP_ERR_INVALID_SIZE, ESP_ERR_TIMEOUT };
enum { SPI_TRANS_USE_RXDATA = 1, SPI_TRANS_DMA_USE_PSRAM = 2 };
struct spi_transaction_t {
    uint32_t flags, override_freq_hz;
    size_t length, rxlength;
    const void* tx_buffer;
    uint8_t rx_data[4];
};
esp_err_t spi_device_queue_trans(spi_device_handle_t, spi_transaction_t*, uint32_t);
esp_err_t spi_device_get_trans_result(spi_device_handle_t, spi_transaction_t**, uint32_t);
enum spi_host_device_t { SPI2_HOST, SPI3_HOST };
enum { SPI_DMA_CH_AUTO = 1, SPI_DEVICE_HALFDUPLEX = 2, SPI_DEVICE_3WIRE = 4 };
struct spi_bus_config_t {
    int mosi_io_num, miso_io_num, sclk_io_num, quadwp_io_num, quadhd_io_num, max_transfer_sz;
};
struct spi_device_interface_config_t {
    int mode, clock_speed_hz, spics_io_num, flags, queue_size;
};
esp_err_t spi_bus_initialize(spi_host_device_t, const spi_bus_config_t*, int);
esp_err_t spi_bus_add_device(spi_host_device_t, const spi_device_interface_config_t*, spi_device_handle_t*);
esp_err_t spi_bus_get_max_transaction_len(spi_host_device_t, size_t*);
esp_err_t spi_bus_remove_device(spi_device_handle_t);
esp_err_t spi_bus_free(spi_host_device_t);

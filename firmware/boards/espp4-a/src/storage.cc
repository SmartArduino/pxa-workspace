// SPDX-License-Identifier: Apache-2.0
#include "board.h"
#include "espp4_a_sd.h"
#include <driver/sdmmc_host.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_netif_sntp.h>
#include <esp_timer.h>
#include <esp_vfs_fat.h>
#include <esp_wifi.h>
#include <pxa_board_common/sd_volume.h>
#include <pxa_wifi/manager.h>

#if PXA_ESPP4_MAPPED_STORAGE
#include <esp_partition.h>
#include <atomic>
#include <cstring>

namespace {
std::atomic<const esp_partition_t*> mapped_partition{};
const uint8_t* mapped_bytes = nullptr;
esp_partition_mmap_handle_t mapped_handle;
}

// Keep a single read mapping for the lifetime of the internal volume. The
// LittleFS component's global mmap switch would also affect app block devices.
// IDF still handles every program/erase operation and cache invalidation.
void espp4_a::Board::MapInternalStorage() {
    const auto* part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA,
        ESP_PARTITION_SUBTYPE_DATA_LITTLEFS, CONFIG_PXA_STORAGE_PARTITION_LABEL);
    if (!part || part->encrypted || mapped_partition.load()) return;
    const void* bytes = nullptr;
    if (esp_partition_mmap(part, 0, part->size, ESP_PARTITION_MMAP_DATA,
                           &bytes, &mapped_handle) != ESP_OK) {
        ESP_LOGW("espp4_a", "No address space for mapped storage, using partition reads");
        return;
    }
    mapped_bytes = static_cast<const uint8_t*>(bytes);
    mapped_partition.store(part, std::memory_order_release);
    ESP_LOGI("espp4_a", "Mapped internal volume for reads: %lu bytes", (unsigned long)part->size);
}

extern "C" esp_err_t __real_esp_partition_read(const esp_partition_t*, size_t, void*, size_t);
extern "C" esp_err_t __wrap_esp_partition_read(const esp_partition_t* part, size_t offset, void* dest, size_t count) {
    if (part && part == mapped_partition.load(std::memory_order_acquire) && dest &&
        offset <= part->size && count <= part->size - offset) {
        std::memcpy(dest, mapped_bytes + offset, count);
        return ESP_OK;
    }
    return __real_esp_partition_read(part, offset, dest, count);
}
#endif

namespace espp4_a {

constexpr auto kSdPower = gpio_num_t(PXA_ESPP4_SD_POWER_GPIO);
constexpr uint64_t kSdSignals = (1ULL << 39) | (1ULL << 40) | (1ULL << 41) |
    (1ULL << 42) | (1ULL << 43) | (1ULL << 44);

bool Board::StartRadio() {
    radio_deadline_us_ = esp_timer_get_time() + 8000000;
    return xTaskCreate([](void* c) {
        auto* b = static_cast<Board*>(c);
        pxa_wifi::Config config; config.ssid_prefix = PXA_ESPP4_WIFI_PREFIX;
        b->wifi_enabled_ = pxa_board_wifi_get_enabled();
        if (pxa_wifi::Manager::GetInstance().Initialize(config)) {
            esp_sntp_config_t clock = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
            clock.wait_for_sync = false;
            (void)esp_netif_sntp_init(&clock);
            if (b->wifi_enabled_) pxa_wifi::Manager::GetInstance().StartStation();
            b->wifi_ready_ = true;
        }
        b->CompleteRadioStartup();
        ESP_LOGI(kTag, "Radio startup finished at %lu ms",
                 static_cast<unsigned long>(esp_log_timestamp()));
        vTaskDelete(nullptr);
    }, "espp4_wifi", 6144, this, 2, nullptr) == pdPASS;
}

bool Board::WaitForRadio() {
    while (!wifi_init_done_.load(std::memory_order_acquire) &&
           esp_timer_get_time() < radio_deadline_us_)
        vTaskDelay(pdMS_TO_TICKS(10));
    return wifi_init_done_.load(std::memory_order_acquire);
}

void Board::CompleteRadioStartup() {
    wifi_init_done_.store(true);
    MountRequestedSd();
}

void Board::MountRequestedSd() {
    // The two boot tasks can meet on either side of the radio deadline.
    SdMount expected = SdMount::Requested;
    if (wifi_init_done_.load() && sd_mount_.compare_exchange_strong(expected, SdMount::Claimed))
        MountSd(sd_power_on_at_us_);
}

void Board::PrepareCatalogStorage() {
    if (!sd_power_on_at_us_) return;
    if (!WaitForRadio()) ESP_LOGI(kTag, "Waiting for radio before mounting TF");
    SdMount expected = SdMount::Idle;
    if (sd_mount_.compare_exchange_strong(expected, SdMount::Requested)) MountRequestedSd();
}

int64_t Board::BeginSdPowerCycle() {
#if PXA_ESPP4_SD_DETECT_GPIO >= 0
    const gpio_config_t detect = {.pin_bit_mask = 1ULL << PXA_ESPP4_SD_DETECT_GPIO, .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE};
    if (gpio_config(&detect) != ESP_OK || gpio_get_level(gpio_num_t(PXA_ESPP4_SD_DETECT_GPIO))) {
        ESP_LOGI(kTag, "No SD card detected");
        return 0;
    }
#endif
    // Q1 is a high-side P-MOSFET: high switches VDD33 off. Discharge the
    // card through the CMD/D0-D3 pull-ups, then release its signals.
    // Merely resetting P4 does not reset a card left in a failed transfer.
    const gpio_config_t power = {.pin_bit_mask = 1ULL << kSdPower, .mode = GPIO_MODE_OUTPUT};
    // Limit the P-MOS gate slew rate: the default drive can disconnect the USB
    // UART bridge when an inserted card is powered. Keep SD signal drive unchanged.
    if (gpio_set_level(kSdPower, 1) != ESP_OK ||
        gpio_set_drive_capability(kSdPower, GPIO_DRIVE_CAP_0) != ESP_OK ||
        gpio_config(&power) != ESP_OK) return 0;
    const gpio_config_t discharge = {.pin_bit_mask = kSdSignals, .mode = GPIO_MODE_OUTPUT};
    if (gpio_config(&discharge) != ESP_OK) return 0;
    for (int pin = 39; pin <= 44; ++pin) gpio_set_level(gpio_num_t(pin), 0);
    return esp_timer_get_time() + 2000000;
}

void Board::MountSd(int64_t power_on_at_us) {
    const int64_t discharge_left = power_on_at_us - esp_timer_get_time();
    if (discharge_left > 0)
        vTaskDelay(pdMS_TO_TICKS((discharge_left + 999) / 1000) + 1);
    const gpio_config_t release = {.pin_bit_mask = kSdSignals, .mode = GPIO_MODE_INPUT};
    if (gpio_config(&release) != ESP_OK || gpio_set_level(kSdPower, 0) != ESP_OK) return;
    vTaskDelay(pdMS_TO_TICKS(50));
#if PXA_ESPP4_SD_DETECT_GPIO >= 0
    if (gpio_get_level(gpio_num_t(PXA_ESPP4_SD_DETECT_GPIO))) {
        ESP_LOGI(kTag, "No SD card inserted"); return;
    }
#endif
    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    // Four-bit multi-block transfers are retained. Higher clocks currently
    // fail the card's write/CRC tests on this board; use the verified timing.
    host.slot = SDMMC_HOST_SLOT_0; host.max_freq_khz = 2500;
    host.do_transaction = espp4_a_sd_transaction;
    host.flags = SDMMC_HOST_FLAG_1BIT | SDMMC_HOST_FLAG_4BIT | SDMMC_HOST_FLAG_DEINIT_ARG;
    // The slot-0 bus guard serializes the FAT volume's DMA and bounce copies.
    // Keep the bounce buffer in DMA-capable PSRAM so unaligned reads still
    // work while audio/video have reserved the internal DMA heap.
    constexpr size_t bounce_bytes = 16 * 1024;
    constexpr size_t dma_align = 128;
    auto* bounce = heap_caps_aligned_alloc(dma_align, bounce_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA);
    if (bounce && heap_caps_get_allocated_size(bounce) % dma_align) {
        heap_caps_free(bounce);
        bounce = nullptr;
    }
    if (!bounce) {
        // Some SDK configurations cannot allocate external DMA memory.
        // Reserve the original eight-sector buffer internally in that case.
        bounce = heap_caps_aligned_alloc(dma_align, 4096, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
    }
    host.dma_aligned_buffer = bounce;
    host.unaligned_multi_block_rw_max_chunk_size = bounce ? heap_caps_get_allocated_size(bounce) / 512 : 8;
    sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
    slot.width = 4; slot.clk = GPIO_NUM_43; slot.cmd = GPIO_NUM_44;
    slot.d0 = GPIO_NUM_39; slot.d1 = GPIO_NUM_40; slot.d2 = GPIO_NUM_41; slot.d3 = GPIO_NUM_42;
    slot.cd = gpio_num_t(PXA_ESPP4_SD_DETECT_GPIO); slot.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;
    const esp_vfs_fat_sdmmc_mount_config_t mount = {.format_if_mount_failed = false,
        .max_files = 8, .allocation_unit_size = 16384};
    sdmmc_card_t* card = nullptr;
    const auto result = esp_vfs_fat_sdmmc_mount(CONFIG_PXA_MOUNT_POINT "/sdcard", &host, &slot, &mount, &card);
    if (result == ESP_OK) {
        sdmmc_card_print_info(stdout, card);
        const auto registered = pxa_board::RegisterSdVolumeCached(CONFIG_PXA_MOUNT_POINT "/sdcard", card);
        ESP_LOGI(kTag, "SDMMC0 volume: %ld", long(registered));
        ESP_LOGI(kTag, "TF bus: %u-bit, %d kHz, external 3.3 V", 1u << card->log_bus_width, card->max_freq_khz);
        if (bounce) ESP_LOGI(kTag, "TF DMA bounce: %u bytes", unsigned(heap_caps_get_allocated_size(bounce)));
#ifdef PXA_ESPP4_SD_SELFTEST
        espp4_a_sd_device_test(CONFIG_PXA_MOUNT_POINT "/sdcard");
#endif
    } else {
        heap_caps_free(bounce);
        ESP_LOGW(kTag, "SD card unavailable (%s); contents preserved", esp_err_to_name(result));
    }
}

void Board::Status() {
    if (!system_) return;
    pxsys_system_status_snapshot_t s;
    pxsys_system_status_snapshot_init(&s);
    s.brightness_supported = true; s.brightness_percent = light_.percent();
    s.volume_supported = audio_ready_; s.volume_percent = audio_.volume();
    Carrier::UpdatePower(s);
    auto& wifi = pxa_wifi::Manager::GetInstance();
    const bool connected = wifi_ready_ && wifi.IsConnected();
    s.wifi_supported = wifi_ready_; s.wifi_enabled = wifi_ready_ && wifi_enabled_;
    s.network_connected = s.wifi_connected = connected;
    s.network_type = connected ? PXSYS_NETWORK_WIFI : PXSYS_NETWORK_NONE;
    const int rssi = connected ? wifi.GetRssi() : -100;
    s.network_signal_level = s.wifi_signal_level = !connected || rssi == 0 ? 0 : rssi >= -55 ? 4 : rssi >= -67 ? 3 : rssi >= -75 ? 2 : 1;
    (void)pxa_board_update_status(&s);
    // The Bluetooth controller becomes reachable once the SDIO driver has initialized.
    s.bluetooth_supported = s.bluetooth_supported && wifi_ready_;
    (void)pxsys_system_status_service_update(pxsys_standard_system_status(system_), &s);
}

bool Board::SetWifi(bool enabled) {
    if (!wifi_ready_ || !pxa_board_wifi_set_enabled(enabled)) return false;
    wifi_enabled_ = enabled;
    auto& wifi = pxa_wifi::Manager::GetInstance();
    if (enabled) wifi.StartStation();
    else { wifi.StopConfigAp(); wifi.StopStation(); }
    Status(); return true;
}

}  // namespace espp4_a

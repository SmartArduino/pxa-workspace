// SPDX-License-Identifier: MIT
#include "t_deck.h"
#include <cerrno>
#include <sys/stat.h>
#include <driver/sdspi_host.h>
#include <esp_littlefs.h>
#include <esp_log.h>
#include <esp_partition.h>
#include <esp_vfs_fat.h>
#include <diskio_sdmmc.h>
#include <sdmmc_cmd.h>
#include <pxa/pxa_esp_storage.h>
#include <pxa/pxa_esp_system_font.h>

namespace lilygo_t_deck {

bool TDeck::InitializeSd() {
    const auto* board=pxa_board_selected();
    const bool primary=CONFIG_PXA_STORAGE_PARTITION_LABEL[0] &&
        (esp_littlefs_mounted(CONFIG_PXA_STORAGE_PARTITION_LABEL) ||
         (board && board->initialize_before_storage && esp_partition_find_first(
             ESP_PARTITION_TYPE_DATA,ESP_PARTITION_SUBTYPE_DATA_LITTLEFS,CONFIG_PXA_STORAGE_PARTITION_LABEL)));
    const char* mount=primary?CONFIG_PXA_MOUNT_POINT "/sdcard":CONFIG_PXA_MOUNT_POINT;
    if(primary && mkdir(mount,0775)!=0 && errno!=EEXIST && errno!=ENOENT)return false;
    // The card shares SPI2 with the display; the SPI master arbitrates the
    // bus between the two devices.
    sdmmc_host_t host = SDSPI_HOST_DEFAULT();
    host.slot = SPI2_HOST;
    host.max_freq_khz = CONFIG_PXA_TDECK_SD_CLOCK_KHZ;
    sdspi_device_config_t slot = SDSPI_DEVICE_CONFIG_DEFAULT();
    slot.host_id = SPI2_HOST;
    slot.gpio_cs = gpio_num_t(kSdCs);
    const esp_vfs_fat_sdmmc_mount_config_t config = {
        .format_if_mount_failed = false, .max_files = 8, .allocation_unit_size = 16 * 1024,
    };
    sdmmc_card_t* card = nullptr;
    // Retry slowly only when a card answered: an empty socket is probed once.
    static bool responded;
    responded = false;
    host.do_transaction = [](int handle, sdmmc_command_t* command) {
        const esp_err_t result = sdspi_host_do_transaction(handle, command);
        if (result == ESP_OK) responded = true;
        return result;
    };
    auto error = esp_vfs_fat_sdspi_mount(mount, &host, &slot, &config, &card);
    if (error != ESP_OK && responded && host.max_freq_khz > 800) {
        ESP_LOGW(kTag, "SD mount at %d kHz: %s; retrying at 800 kHz",
                 host.max_freq_khz, esp_err_to_name(error));
        host.max_freq_khz = 800;
        error = esp_vfs_fat_sdspi_mount(mount, &host, &slot, &config, &card);
    }
    if (error != ESP_OK) {
        ESP_LOGW(kTag, "SD mount: %s (card is never auto-formatted)", esp_err_to_name(error));
        // Keep the socket deselected so it cannot disturb the display.
        (void)gpio_set_direction(gpio_num_t(kSdCs), GPIO_MODE_OUTPUT);
        (void)gpio_set_level(gpio_num_t(kSdCs), 1);
        return false;
    }
    card->host.do_transaction = sdspi_host_do_transaction;
    ESP_LOGI(kTag, "SD mounted at %s: %llu MiB, SPI %d kHz", mount,
             static_cast<unsigned long long>(card->csd.capacity) * card->csd.sector_size / (1024 * 1024),
             card->real_freq_khz);
    char drive[8];
    std::snprintf(drive, sizeof(drive), "%u:", unsigned(ff_diskio_get_pdrv_card(card)));
    DWORD free_clusters = 0;
    FATFS* filesystem = nullptr;
    uint32_t allocation_unit = 0;
    if (f_getfree(drive, &free_clusters, &filesystem) == FR_OK && filesystem) {
#if FF_MAX_SS != FF_MIN_SS
        allocation_unit = uint32_t(filesystem->csize) * filesystem->ssize;
#else
        allocation_unit = uint32_t(filesystem->csize) * FF_MIN_SS;
#endif
    }
    uint64_t total = 0, free = 0;
    const bool space_known = esp_vfs_fat_info(mount, &total, &free) == ESP_OK;
    const auto storage = pxa_esp_storage_register_fat(mount, "SD card", &card->cid,
        sizeof(card->cid), total, free, space_known ? 3 : 0, allocation_unit);
    if (storage != PXA_STATUS_OK)
        ESP_LOGW(kTag, "SD data volume registration: %ld", long(storage));
    else {
        const auto media = pxa_esp_storage_select_app_media(mount);
        if (media != PXA_STATUS_OK)
            ESP_LOGW(kTag, "Fixed app media volume: %ld", long(media));
        ESP_LOGI(kTag, "SD metadata ready at %lu ms", static_cast<unsigned long>(esp_log_timestamp()));
        // The card is removable: never give up the font in internal storage.
        if (pxa_esp_system_font_prepare(mount, false))
            ESP_LOGI(kTag, "Verified system font: %s", pxa_esp_system_font_path());
    }
    return true;
}

}  // namespace lilygo_t_deck

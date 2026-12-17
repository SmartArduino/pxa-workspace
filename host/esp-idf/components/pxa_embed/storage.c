// SPDX-License-Identifier: Apache-2.0
#include "pxa/pxa_embed.h"
#include "pxa/pxa_esp_storage.h"
#include "esp_littlefs.h"
#include "esp_mac.h"
#include "esp_partition.h"
#include "sdkconfig.h"
#include <string.h>

static pxa_status_t primary_space(void *context, const char *path, uint64_t *total,
                                  uint64_t *free_bytes, uint8_t *known) {
    (void)context;
    (void)path;
    size_t capacity = 0, used = 0;
    *known = 0;
    if (esp_littlefs_info(CONFIG_PXA_STORAGE_PARTITION_LABEL, &capacity, &used) != ESP_OK ||
        used > capacity)
        return PXA_STATUS_IO_ERROR;
    *total = capacity;
    *free_bytes = capacity - used;
    *known = PXA_VOLUME_TOTAL_KNOWN | PXA_VOLUME_FREE_KNOWN;
    return PXA_STATUS_OK;
}

pxa_status_t pxa_embed_register_littlefs(void) {
    if (!esp_littlefs_mounted(CONFIG_PXA_STORAGE_PARTITION_LABEL)) return PXA_STATUS_BAD_STATE;
    const esp_partition_t *partition = esp_partition_find_first(ESP_PARTITION_TYPE_DATA,
        ESP_PARTITION_SUBTYPE_DATA_LITTLEFS, CONFIG_PXA_STORAGE_PARTITION_LABEL);
    if (!partition || !partition->erase_size) return PXA_STATUS_NOT_FOUND;
    /* Preserve the exact device identity of existing installations. */
    uint8_t identity[32] = {0};
    if (esp_efuse_mac_get_default(identity) != ESP_OK) return PXA_STATUS_UNAVAILABLE;
    memcpy(identity + 6, "onboard-spi-flash", 16);
    pxa_esp_storage_volume_config_t config;
    memset(&config, 0, sizeof(config));
    config.struct_size = sizeof(config);
    config.mount_path = CONFIG_PXA_MOUNT_POINT;
    config.name = "Internal storage";
    config.device_identity = identity;
    config.device_identity_bytes = sizeof(identity);
    config.capabilities = PXA_VOLUME_READ | PXA_VOLUME_WRITE | PXA_VOLUME_RANDOM_READ |
                          PXA_VOLUME_INSTALLABLE | PXA_VOLUME_PRIVATE_NATIVE;
    config.max_file_bytes = INT32_MAX;
    config.allocation_unit = partition->erase_size;
    config.link_free = 1;
    config.query_space = primary_space;
    /* Request only mounted geometry. Counting used blocks walks the filesystem. */
    size_t capacity = 0;
    if (esp_littlefs_info(CONFIG_PXA_STORAGE_PARTITION_LABEL, &capacity, NULL) == ESP_OK) {
        config.total_bytes = capacity;
        config.space_known = PXA_VOLUME_TOTAL_KNOWN;
    }
    uint64_t epoch = 0;
    return pxa_esp_storage_register_volume_cached(&config, &epoch);
}

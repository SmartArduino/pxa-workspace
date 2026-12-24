// SPDX-License-Identifier: Apache-2.0
#include "esp_log.h"
#include "esp_private/dw_gdma.h"
#include "hal/dw_gdma_ll.h"

esp_err_t __real_dw_gdma_new_channel(const dw_gdma_channel_alloc_config_t *config,
                                     dw_gdma_channel_handle_t *channel);

// IDF restarts DPI from its DMA EOF interrupt on every frame. A late restart
// can miss the next active scan even when the previous framebuffer is valid.
// The public DPI config does not expose the underlying DMA priorities.
esp_err_t __wrap_dw_gdma_new_channel(const dw_gdma_channel_alloc_config_t *config,
                                     dw_gdma_channel_handle_t *channel)
{
    if (!config || config->src.role != DW_GDMA_ROLE_MEM ||
        config->dst.role != DW_GDMA_ROLE_PERIPH_DSI) {
        return __real_dw_gdma_new_channel(config, channel);
    }
    dw_gdma_channel_alloc_config_t dpi = *config;
    dpi.chan_priority = DW_GDMA_LL_CHANNELS_PER_GROUP - 1;
    if (!dpi.intr_priority) dpi.intr_priority = 3;
    esp_err_t err = __real_dw_gdma_new_channel(&dpi, channel);
    if (err == ESP_OK) {
        ESP_LOGI("espp4_a", "DSI DMA priority=%d interrupt=%d", dpi.chan_priority, dpi.intr_priority);
    }
    return err;
}

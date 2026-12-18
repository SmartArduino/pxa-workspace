#pragma once

#include "sdkconfig.h"

#if CONFIG_IDF_TARGET_ESP32S31 && CONFIG_SOC_CACHE_CNT_SUPPORTED && \
    CONFIG_PXADB_TEST_CONTROL && CONFIG_ESP_IPC_ENABLE && !CONFIG_FREERTOS_UNICORE && \
    __has_include("esp_cache_cnt.h")
#define PXADB_S31_COUNTERS 1
namespace pxadb {
void SendS31Counters(unsigned long sequence, const char* action,
                     bool (*send)(unsigned long, const char*, const char*));
}
#else
#define PXADB_S31_COUNTERS 0
#endif

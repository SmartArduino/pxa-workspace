#include "pxadb_s31_counters.h"

#if PXADB_S31_COUNTERS
#include <atomic>
#include <cstdio>
#include <cstring>
#include <inttypes.h>

#include "esp_cache_cnt.h"
#include "esp_cpu.h"
#include "esp_ipc.h"
#include "esp_timer.h"

namespace pxadb {
namespace {
struct Core {
    uint32_t cycles;
    uint32_t retired;
};

// Sample on each CPU, including all its tasks and interrupts. Never interpret
// either counter as guest-only. The host differences the low words modulo 2^32.
void ReadCore(void* arg) {
    auto* core = static_cast<Core*>(arg);
    core->cycles = esp_cpu_get_cycle_count();
    asm volatile("csrr %0, minstret" : "=r"(core->retired) :: "memory");
}

struct Unit {
    esp_cache_cnt_unit_info_t info;
    esp_cache_cnt_data_t data;
};

std::atomic_flag busy = ATOMIC_FLAG_INIT;
bool running = false;
struct Unlock {
    ~Unlock() { busy.clear(); }
};
}  // namespace

void SendS31Counters(unsigned long sequence, const char* action,
                     bool (*send)(unsigned long, const char*, const char*)) {
    const bool start = strcmp(action, "START") == 0;
    const bool stop = strcmp(action, "STOP") == 0;
    if (!start && !stop && strcmp(action, "READ") != 0) {
        send(sequence, "ERR", "invalid_counter_action");
        return;
    }
    if (busy.test_and_set()) {
        send(sequence, "ERR", "counters_busy");
        return;
    }
    Unlock release;
    if (!start && !running) {
        send(sequence, "ERR", "counters_inactive");
        return;
    }

    // START also restarts an abandoned window. No polling task or timer.
    if (start) running = esp_cache_cnt_start() == ESP_OK;
    if (!running || (stop && esp_cache_cnt_stop() != ESP_OK)) {
        send(sequence, "ERR", "counter_control_failed");
        return;
    }
    if (stop) running = false;
    Core cores[2] = {};
    Unit units[CONFIG_SOC_CACHE_CNT_UNITS_NUM] = {};
    const int64_t us = esp_timer_get_time();
    bool ok = true;
    for (unsigned i = 0; i < 2; ++i) {
        ok &= esp_ipc_call_blocking(i, ReadCore, &cores[i]) == ESP_OK;
    }
    for (size_t i = 0; i < CONFIG_SOC_CACHE_CNT_UNITS_NUM; ++i) {
        ok &= esp_cache_cnt_get_unit_info(i, &units[i].info) == ESP_OK;
        ok &= esp_cache_cnt_get(i, &units[i].data) == ESP_OK;
    }
    if (!ok) {
        if (running) esp_cache_cnt_stop();
        running = false;
        send(sequence, "ERR", "counter_sample_failed");
        return;
    }
    // Capture all units before writing anything to the serial transport.
    char payload[256];
    for (const auto& unit : units) {
        const auto& d = unit.data;
        snprintf(payload, sizeof(payload),
                 "unit=%s;mask=%" PRIu32 ";accesses=%" PRIu32 ";fills=%" PRIu32
                 ";stall_events=%" PRIu32 ";conflicts=%" PRIu32 ";writebacks=%" PRIu32,
                 unit.info.name, d.valid_mask, d.accesses, d.line_fills,
                 d.stall_events, d.conflicts, d.writebacks);
        if (!send(sequence, "DATA", payload)) return;
    }
    snprintf(payload, sizeof(payload),
             "us=%" PRId64 ";cycles0=%" PRIu32 ";inst0=%" PRIu32
             ";cycles1=%" PRIu32 ";inst1=%" PRIu32 ";running=%u",
             us, cores[0].cycles, cores[0].retired, cores[1].cycles, cores[1].retired,
             static_cast<unsigned>(running));
    send(sequence, "OK", payload);
}
}  // namespace pxadb
#endif

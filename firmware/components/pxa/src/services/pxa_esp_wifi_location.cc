// SPDX-License-Identifier: Apache-2.0
#include <pxa_ext/wifi_location.h>
#include <pxa_wifi/manager.h>
#include <esp_timer.h>
#include <algorithm>
#include <cstring>
#include <mutex>

extern "C" pxa_status_t pxa_esp_wifi_location_read(void*, pxa_wl_snapshot_t* out) {
    static std::mutex lock;
    static uint32_t ticket;
    static int64_t attempted;
    static pxa_status_t last_status = PXA_STATUS_UNAVAILABLE;
    static pxa_wl_snapshot_t latest{};
    std::lock_guard<std::mutex> guard(lock);
    auto& wifi = pxa_wifi::Manager::GetInstance();
    const auto now = esp_timer_get_time();
    if (attempted && now - attempted < 10000000) {
        *out = latest;
        return last_status;
    }
    // A recent settings scan is already suitable for positioning.
    if (!ticket) ticket = wifi.RequestScan(false, false);
    pxa_wifi::Snapshot snapshot;
    const auto status = wifi.ReadScan(ticket, snapshot);
    if (status == pxa_wifi::ScanStatus::Waiting) return PXA_STATUS_WOULD_BLOCK;
    ticket = 0;
    attempted = now;
    latest = {};
    if (status == pxa_wifi::ScanStatus::Ready && snapshot->observed_at_us &&
        now - snapshot->observed_at_us <= 30000000) {
        for (size_t i = 0; i < snapshot->count && latest.count < PXA_WL_MAX_APS; ++i) {
            const auto& ap = snapshot->rows[i];
            const auto n = std::strlen(ap.ssid);
            static constexpr uint8_t missing[6]{};
            if ((ap.bssid[0] & 3) || !std::memcmp(ap.bssid, missing, sizeof(missing)) ||
                (n >= 6 && !std::strcmp(ap.ssid + n - 6, "_nomap"))) continue;
            auto& item = latest.aps[latest.count++];
            std::memcpy(item.bssid, ap.bssid, sizeof(item.bssid));
            item.rssi = ap.rssi;
            std::memcpy(item.ssid, ap.ssid, std::min(n, sizeof(item.ssid) - 1));
        }
        latest.timestamp_us = snapshot->observed_at_us;
    }
    *out = latest;
    last_status = latest.count >= 2 ? PXA_STATUS_OK : PXA_STATUS_UNAVAILABLE;
    return last_status;
}

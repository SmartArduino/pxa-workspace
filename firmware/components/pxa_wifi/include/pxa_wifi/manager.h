// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <esp_wifi.h>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>

namespace pxa_wifi {
struct Config {
    const char* ssid_prefix = "PXA";
    bool station_for_picker = false;
    // Rescue may reuse existing credentials without changing the main firmware's list.
    bool persist_networks = true;
};
enum class Event { Connected, Disconnected, ConfigModeEnter, ConfigModeExit };
struct JoinFailure {
    enum class Cause {
        None,
        Disconnected,
        AssociationTimeout,
        DhcpTimeout,
        SwitchFailed,
        CredentialsMissing,
        ConfigureFailed,
        StartFailed
    };
    Cause cause = Cause::None;
    int code = 0;
    char ssid[33]{};
};
struct ConnectedAp {
    wifi_ap_record_t record{};
    bool bssid_from_scan = false;
    bool used_password = false;
};
struct Network {
    char ssid[33];
    uint8_t bssid[6];
    int8_t rssi;
    uint8_t channel;
    wifi_auth_mode_t authmode;
};
struct Scan {
    static constexpr size_t capacity = 32;
    Network rows[capacity];
    size_t count = 0;
    int64_t observed_at_us = 0;
};
using Snapshot = std::shared_ptr<const Scan>;
enum class ScanStatus { Waiting, Ready, Failed };

// One process-lifetime radio. The IDF event loop owns transitions and NVS writes
// on join. No polling task, waiting UI task, or second scanner for location.
class Manager {
public:
    static Manager& GetInstance();
    bool Initialize(const Config& config);
    void SetEventCallback(std::function<void(Event)> callback);
    void StartStation();
    void StopStation();
    void StartConfigAp();
    void StopConfigAp();
    bool IsConnected() const;
    int GetRssi() const;
    bool GetConnectedAccessPoint(ConnectedAp* out) const;
    bool ReadJoinTarget(char* name, size_t capacity, JoinFailure* failure) const;
    bool Connect(const char* ssid, const char* password);
    bool ConnectSaved(const char* ssid);
    bool Forget(const char* ssid);
    using Name = char[33];
    static constexpr size_t max_saved = 10;
    size_t SavedNames(Name* out, size_t capacity) const;
    // Concurrent requests share a ticket. Only an explicit settings action
    // can leave a provisioning AP. Zero denotes rejected work.
    uint32_t RequestScan(bool refresh, bool picker);
    ScanStatus ReadScan(uint32_t ticket, Snapshot& result) const;

private:
    Manager() = default;
};
} // namespace pxa_wifi

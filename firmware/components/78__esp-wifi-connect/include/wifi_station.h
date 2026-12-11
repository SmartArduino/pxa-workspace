#ifndef _WIFI_STATION_H_
#define _WIFI_STATION_H_

#include <string>
#include <vector>
#include <functional>
#include <mutex>
#include <atomic>

#include <esp_event.h>
#include <esp_timer.h>
#include <esp_netif.h>
#include <esp_wifi_types_generic.h>

// WiFi power save level enumeration
enum class WifiPowerSaveLevel {
    LOW_POWER,    // Maximum power saving (WIFI_PS_MAX_MODEM)
    BALANCED,     // Minimum power saving (WIFI_PS_MIN_MODEM)
    PERFORMANCE,  // No power saving (WIFI_PS_NONE) - full power
};

struct WifiApRecord {
    std::string ssid;
    int channel;
    uint8_t bssid[6];
};

struct WifiJoinFailure {
    enum class Cause { None, Disconnected, AssociationTimeout, DhcpTimeout, SwitchFailed,
                       CredentialsMissing, ConfigureFailed, StartFailed };
    Cause cause = Cause::None;
    int code = 0;
    char ssid[33]{};
};

struct WifiConnectedAp {
    wifi_ap_record_t record{};
    bool bssid_from_scan = false;
    bool used_password = false;
};

struct WifiNetwork {
    std::string ssid;
    int8_t rssi = 0;
    wifi_auth_mode_t authmode = WIFI_AUTH_OPEN;
    uint8_t bssid[6]{};
    int64_t observed_at_us = 0;
    uint8_t channel = 0;
};

/**
 * WifiStation - WiFi station mode handler
 * 
 * This class handles connecting to WiFi access points in station mode.
 * Note: WiFi driver must be initialized before using this class.
 */
class WifiStation {
public:
    WifiStation();
    ~WifiStation();

    // Delete copy constructor and assignment operator
    WifiStation(const WifiStation&) = delete;
    WifiStation& operator=(const WifiStation&) = delete;

    void AddAuth(const std::string &&ssid, const std::string &&password);
    void ReadJoinTarget(char* ssid, size_t capacity, WifiJoinFailure* failure = nullptr);
    bool GetConnectedAccessPoint(WifiConnectedAp* out);
    bool ScanNetworks(std::vector<WifiNetwork>* networks, bool force_refresh = false,
                      bool wait_for_station = false);
    // Enqueue a copied request; true means accepted. OnConnected/IP reports
    // readiness later, without blocking the caller on NVS or the radio driver.
    bool Connect(const std::string& ssid, const std::string& password);
    bool ConnectSaved(const std::string& ssid);
    void Start();
    void Stop();
    bool IsConnected();
    bool WaitForConnected(int timeout_ms = 10000);
    int8_t GetRssi();
    std::string GetSsid() const { return ssid_; }
    std::string GetIpAddress() const { return ip_address_; }
    uint8_t GetChannel();
    void SetPowerSaveLevel(WifiPowerSaveLevel level);

    void OnConnect(std::function<void(const std::string& ssid)> on_connect);
    void OnConnected(std::function<void(const std::string& ssid)> on_connected);
    void OnDisconnected(std::function<void(int reason)> on_disconnected);
    void OnScanBegin(std::function<void()> on_scan_begin);
    void SetScanIntervalRange(int min_interval_seconds, int max_interval_seconds);

private:
    EventGroupHandle_t event_group_;
    esp_timer_handle_t timer_handle_ = nullptr;
    esp_event_handler_instance_t instance_any_id_ = nullptr;
    esp_event_handler_instance_t instance_got_ip_ = nullptr;
    esp_event_handler_instance_t instance_control_ = nullptr;
    std::atomic<bool> manual_connect_pending_{false};
    std::atomic<uint32_t> connect_generation_{0};
    int64_t disconnect_deadline_us_ = 0;
    esp_err_t disconnect_result_ = ESP_OK;
    bool manual_joining_ = false;
    bool link_ready_ = false;
    std::atomic<bool> connecting_{false};
    std::string selected_ssid_;
    std::string selected_password_;
    esp_netif_t* station_netif_ = nullptr;
    std::string ssid_;
    std::string password_;
    std::string ip_address_;
    int8_t max_tx_power_;
    uint8_t remember_bssid_;
    int reconnect_count_ = 0;
    
    // Exponential backoff for scan interval
    int scan_min_interval_microseconds_ = 10 * 1000 * 1000;   // Default 10 seconds
    int scan_max_interval_microseconds_ = 300 * 1000 * 1000;  // Default 5 minutes
    int scan_current_interval_microseconds_ = 10 * 1000 * 1000;  // Current interval
    int64_t retry_deadline_us_ = 0;
    std::function<void(const std::string& ssid)> on_connect_;
    std::function<void(const std::string& ssid)> on_connected_;
    std::function<void(int reason)> on_disconnected_;
    std::function<void()> on_scan_begin_;
    std::vector<WifiApRecord> connect_queue_;
    std::vector<WifiNetwork> cached_scan_results_;
    int64_t cached_scan_at_us_ = 0;
    wifi_event_sta_connected_t association_{};
    std::string requested_join_ssid_, active_join_ssid_;
    WifiJoinFailure join_failure_{};
    bool manual_failure_ = false;  // Keep the user's result across fallback to another SSID.
    void RecordJoinFailure(const std::string& ssid, WifiJoinFailure::Cause cause, int code, bool manual);
    bool association_used_password_ = false;
    bool scan_succeeded_ = false;
    int64_t scan_deadline_us_ = 0; // Protected by manual_scan_mutex_.
    bool direct_join_ = false;     // Event-loop owner only.
    std::mutex manual_scan_mutex_;
    bool was_connected_ = false;  // Track if we were connected before disconnection

    void HandleScanResult();
    void ScheduleScan();
    bool ArmRetryTimer(int64_t delay_us);
    esp_err_t StartRadioScan();
    void StartAutomaticScan();
    void HandleRetryTimer();
    void StartConnect();
    bool TrySavedConnection(const WifiApRecord& ap);
    bool QueueConnection(const std::string& ssid, const std::string* password);
    void ConnectNow(std::string ssid, std::string password);
    void ContinueDisconnect();
    void StartSelectedConnection();
    void ClearSelection();
    static void ControlEventHandler(void*, esp_event_base_t, int32_t, void*);
    void UpdateScanInterval();  // Exponential backoff for scan interval
    static void WifiEventHandler(void* arg, esp_event_base_t event_base, int32_t event_id, void* event_data);
    static void IpEventHandler(void* arg, esp_event_base_t event_base, int32_t event_id, void* event_data);
};

#endif // _WIFI_STATION_H_

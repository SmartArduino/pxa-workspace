#include "wifi_station.h"
#include <cstdio>
#include <cstring>
#include <algorithm>

#include <freertos/FreeRTOS.h>
#include <freertos/event_groups.h>
#include <esp_log.h>
#include <esp_wifi.h>
#include <nvs.h>
#include "nvs_flash.h"
#include <esp_netif.h>
#include <esp_system.h>
#include "ssid_manager.h"

#define TAG "WifiStation"
#define WIFI_EVENT_CONNECTED BIT0
#define WIFI_EVENT_STOPPED BIT1
#define WIFI_EVENT_SCAN_DONE_BIT BIT2
#define WIFI_STATION_STARTED_BIT (1U << 3)
#define MAX_RECONNECT_COUNT 5

ESP_EVENT_DEFINE_BASE(PXA_WIFI_CONTROL_EVENT);
namespace {
constexpr int32_t kConnectRequest = 1;
constexpr int32_t kRetryTimer = 2;
constexpr int32_t kCheckLink = 3;
constexpr int kScanTimeoutMs = 15000;
constexpr int64_t kDisconnectCheckUs = 2000000;
constexpr int64_t kDisconnectTimeoutUs = 12000000;
constexpr int64_t kJoinTimeoutUs = 30000000;
constexpr int64_t kPreferredAssociationTimeoutUs = 12000000;
constexpr int64_t kFallbackDelayUs = 1000000;
struct ControlRequest {
    WifiStation* owner;
    uint32_t generation;
};
struct ConnectRequest {
    ControlRequest control;
    bool use_saved;
    char ssid[33];
    char password[65];
};
}

WifiStation::WifiStation() {
    // Create the event group
    event_group_ = xEventGroupCreate();

    // 读取配置
    nvs_handle_t nvs;
    esp_err_t err = nvs_open("wifi", NVS_READONLY, &nvs);
    if (err != ESP_OK) {
        max_tx_power_ = 0;
        remember_bssid_ = 0;
    } else {
        err = nvs_get_i8(nvs, "max_tx_power", &max_tx_power_);
        if (err != ESP_OK) {
            max_tx_power_ = 0;
        }
        err = nvs_get_u8(nvs, "remember_bssid", &remember_bssid_);
        if (err != ESP_OK) {
            remember_bssid_ = 0;
        }
        nvs_close(nvs);
    }
}

WifiStation::~WifiStation() {
    Stop();
    if (event_group_) {
        vEventGroupDelete(event_group_);
        event_group_ = nullptr;
    }
}

void WifiStation::AddAuth(const std::string &&ssid, const std::string &&password) {
    auto& ssid_manager = SsidManager::GetInstance();
    ssid_manager.AddSsid(ssid, password);
}

// Keep each BSSID for property lookup, but present the strongest AP per SSID in the picker.
static void copy_visible_networks(const std::vector<WifiNetwork>& access_points,
                                  std::vector<WifiNetwork>* networks) {
    networks->clear();
    for (const auto& ap : access_points) {
        if (std::none_of(networks->begin(), networks->end(),
                         [&](const WifiNetwork& row) { return row.ssid == ap.ssid; }))
            networks->push_back(ap);
    }
}

static bool has_bssid(const uint8_t* address) {
    static constexpr uint8_t empty[6]{};
    return std::memcmp(address, empty, sizeof(empty)) != 0;
}

void WifiStation::ReadJoinTarget(char* ssid, size_t capacity, WifiJoinFailure* failure) {
    if (!ssid || !capacity) return;
    std::lock_guard<std::mutex> lock(manual_scan_mutex_);
    const char* target = manual_connect_pending_ ? requested_join_ssid_.c_str()
                       : connecting_ ? active_join_ssid_.c_str() : "";
    std::snprintf(ssid, capacity, "%s", target);
    if (failure) *failure = join_failure_;
}

void WifiStation::RecordJoinFailure(const std::string& ssid, WifiJoinFailure::Cause cause, int code, bool manual) {
    std::lock_guard<std::mutex> lock(manual_scan_mutex_);
    if (!manual && (manual_failure_ || manual_connect_pending_)) return;
    manual_failure_ = manual;
    join_failure_.cause = cause;
    join_failure_.code = code;
    std::snprintf(join_failure_.ssid, sizeof(join_failure_.ssid), "%s", ssid.c_str());
}

bool WifiStation::GetConnectedAccessPoint(WifiConnectedAp* out) {
    if (!out || !IsConnected()) return false;
    *out = {};
    auto& ap = out->record;
    if (esp_wifi_sta_get_ap_info(&ap) != ESP_OK || !ap.ssid[0]) return false;
    const auto name = reinterpret_cast<const char*>(ap.ssid);
    const size_t length = strnlen(name, 32);
    std::lock_guard<std::mutex> lock(manual_scan_mutex_);
    if (!IsConnected()) return false;
    // Some hosted radios populate only SSID, channel and RSSI in get_ap_info.
    // Association metadata is authoritative until the radio roams.
    if (!has_bssid(ap.bssid)) ap.authmode = WIFI_AUTH_MAX;
    if (association_.ssid_len == length && std::memcmp(association_.ssid, name, length) == 0 &&
        (!ap.primary || !association_.channel || ap.primary == association_.channel) &&
        (!has_bssid(ap.bssid) || !has_bssid(association_.bssid) ||
         std::memcmp(ap.bssid, association_.bssid, 6) == 0)) {
        out->used_password = association_used_password_;
        if (!ap.primary) ap.primary = association_.channel;
        if (!has_bssid(ap.bssid) && has_bssid(association_.bssid))
            std::memcpy(ap.bssid, association_.bssid, 6);
        if (ap.authmode == WIFI_AUTH_MAX && (association_.authmode != WIFI_AUTH_OPEN ||
            (has_bssid(association_.bssid) && !out->used_password)))
            ap.authmode = association_.authmode;
    }
    if (out->used_password && ap.authmode == WIFI_AUTH_OPEN) ap.authmode = WIFI_AUTH_MAX;
    if (cached_scan_at_us_ && esp_timer_get_time() - cached_scan_at_us_ < 5 * 60 * 1000000) {
        const WifiNetwork* match = nullptr;
        for (const auto& candidate : cached_scan_results_) {
            if (candidate.ssid.size() != length || candidate.ssid.compare(0, length, name, length) ||
                !has_bssid(candidate.bssid)) continue;
            if (has_bssid(ap.bssid)) {
                if (std::memcmp(ap.bssid, candidate.bssid, 6) != 0) continue;
            } else if (ap.primary == 0 || ap.primary != candidate.channel) continue;
            if (match && std::memcmp(match->bssid, candidate.bssid, 6) != 0) {
                match = nullptr;
                break;
            }
            match = &candidate;
        }
        if (match) {
            if (!has_bssid(ap.bssid)) {
                std::memcpy(ap.bssid, match->bssid, 6);
                out->bssid_from_scan = true;
            }
            if ((ap.authmode == WIFI_AUTH_MAX) && !(out->used_password && match->authmode == WIFI_AUTH_OPEN))
                ap.authmode = match->authmode;
        }
    }
    return true;
}

bool WifiStation::ScanNetworks(std::vector<WifiNetwork>* networks, bool force_refresh, bool wait_for_station) {
    if (networks == nullptr) return false;
    networks->clear();
    if (wait_for_station) {
        // The settings worker can run before STA_START chooses the preferred AP.
        // Let that decision finish before the first survey can contend for the radio.
        const auto bits = xEventGroupWaitBits(event_group_, WIFI_STATION_STARTED_BIT | WIFI_EVENT_STOPPED,
                                              pdFALSE, pdFALSE, pdMS_TO_TICKS(3000));
        if (!(bits & WIFI_STATION_STARTED_BIT) || (bits & WIFI_EVENT_STOPPED)) return false;
        for (int elapsed_ms = 0; connecting_ || manual_connect_pending_; elapsed_ms += 100) {
            {
                std::lock_guard<std::mutex> lock(manual_scan_mutex_);
                if (cached_scan_at_us_ > 0) break;
            }
            if (elapsed_ms >= kScanTimeoutMs ||
                (xEventGroupWaitBits(event_group_, WIFI_EVENT_STOPPED, pdFALSE, pdFALSE,
                                     pdMS_TO_TICKS(100)) & WIFI_EVENT_STOPPED)) return false;
        }
    }
    {
        std::lock_guard<std::mutex> lock(manual_scan_mutex_);
        // A scan during association can interrupt the module's connection.
        // Keep the last visible list until the connection attempt completes.
        if (manual_connect_pending_.load() || connecting_.load()) {
            copy_visible_networks(cached_scan_results_, networks);
            return true;
        }
        if (!force_refresh && cached_scan_at_us_ > 0 &&
            esp_timer_get_time() - cached_scan_at_us_ < 15 * 1000 * 1000) {
            copy_visible_networks(cached_scan_results_, networks);
            ESP_LOGI(TAG, "Using cached scan (%u networks)", (unsigned)networks->size());
            return true;
        }
    }
    const esp_err_t result = StartRadioScan();
    if (result != ESP_OK) {
        ESP_LOGW(TAG, "Manual scan failed: %s", esp_err_to_name(result));
        return false;
    }
    const EventBits_t bits = xEventGroupWaitBits(
        event_group_, WIFI_EVENT_SCAN_DONE_BIT | WIFI_EVENT_STOPPED, pdFALSE, pdFALSE,
        pdMS_TO_TICKS(kScanTimeoutMs));
    if ((bits & WIFI_EVENT_STOPPED) != 0) return false;
    if ((bits & WIFI_EVENT_SCAN_DONE_BIT) == 0) {
        ESP_LOGW(TAG, "Manual scan timed out");
        std::lock_guard<std::mutex> lock(manual_scan_mutex_);
        if (!cached_scan_results_.empty() && cached_scan_at_us_ > 0 &&
            esp_timer_get_time() - cached_scan_at_us_ < 5 * 60 * 1000 * 1000) {
            copy_visible_networks(cached_scan_results_, networks);
            return true;
        }
        return false;
    }
    std::lock_guard<std::mutex> lock(manual_scan_mutex_);
    if (!scan_succeeded_) return false;
    copy_visible_networks(cached_scan_results_, networks);
    ESP_LOGI(TAG, "Manual scan found %u networks", (unsigned)networks->size());
    return true;
}

bool WifiStation::Connect(const std::string& ssid, const std::string& password) {
    return QueueConnection(ssid, &password);
}

bool WifiStation::ConnectSaved(const std::string& ssid) {
    return QueueConnection(ssid, nullptr);
}

bool WifiStation::QueueConnection(const std::string& ssid, const std::string* password) {
    if (ssid.empty() || ssid.size() > 32 || (password && password->size() > 64)) return false;
    bool expected = false;
    if (!manual_connect_pending_.compare_exchange_strong(expected, true)) return false;
    ConnectRequest request = {};
    request.control = {this, ++connect_generation_};
    std::memcpy(request.ssid, ssid.data(), ssid.size());
    request.use_saved = password == nullptr;
    if (password)
        std::memcpy(request.password, password->data(), password->size());
    // The event loop owns radio transitions and copies the request. NVS and
    // synchronous remote-driver calls must never run under the UI/display lock.
    std::lock_guard<std::mutex> lock(manual_scan_mutex_);
    const esp_err_t result = esp_event_post(PXA_WIFI_CONTROL_EVENT,
        kConnectRequest, &request, sizeof(request), 0);
    if (result != ESP_OK) {
        manual_connect_pending_ = false;
        return false;
    }
    requested_join_ssid_ = ssid;
    join_failure_ = {};
    manual_failure_ = false;
    return true;
}

void WifiStation::ControlEventHandler(void* context, esp_event_base_t,
                                    int32_t event_id, void* data) {
    if (data == nullptr) return;
    auto* station = static_cast<WifiStation*>(context);
    const auto* control = static_cast<const ControlRequest*>(data);
    if (control->owner != station ||
        control->generation != station->connect_generation_.load()) return;
    if (event_id == kRetryTimer) {
        station->HandleRetryTimer();
        return;
    }
    if (event_id == kCheckLink) {
        if (station->was_connected_ && !station->manual_connect_pending_ && !station->connecting_) {
            wifi_ap_record_t ap{};
            if (esp_wifi_sta_get_ap_info(&ap) == ESP_ERR_WIFI_NOT_CONNECT) {
                ESP_LOGW(TAG, "Driver lost its association without a leave event");
                wifi_event_sta_disconnected_t lost{};
                lost.reason = WIFI_REASON_CONNECTION_FAIL;
                WifiEventHandler(station, WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, &lost);
            }
        }
        return;
    }
    if (event_id != kConnectRequest) return;
    const auto* request = static_cast<const ConnectRequest*>(data);
    std::string password;
    if (request->use_saved) {
        if (!SsidManager::GetInstance().FindPassword(request->ssid, password)) {
            station->RecordJoinFailure(request->ssid, WifiJoinFailure::Cause::CredentialsMissing, 0, true);
            station->ClearSelection();
            station->ScheduleScan();
            return;
        }
    } else {
        password = request->password;
    }
    station->ConnectNow(request->ssid, std::move(password));
}

void WifiStation::ClearSelection() {
    selected_ssid_.clear();
    selected_password_.clear();
    manual_joining_ = false;
    disconnect_deadline_us_ = 0;
    manual_connect_pending_ = false;
}

void WifiStation::ConnectNow(std::string ssid, std::string password) {
    direct_join_ = false;
    wifi_ap_record_t current = {};
    if (IsConnected() && ssid == ssid_ && password == password_ &&
        esp_wifi_sta_get_ap_info(&current) == ESP_OK &&
        ssid == reinterpret_cast<const char*>(current.ssid)) {
        SsidManager::GetInstance().SetDefaultSsid(ssid_, password_);
        ClearSelection();
        return;
    }
    // Cancel a scheduled automatic scan before changing the selected network.
    if (timer_handle_ != nullptr) (void)esp_timer_stop(timer_handle_);
    if (esp_wifi_scan_stop() == ESP_OK) {
        std::lock_guard<std::mutex> lock(manual_scan_mutex_);
        scan_deadline_us_ = 0;
        scan_succeeded_ = cached_scan_at_us_ > 0;
        xEventGroupSetBits(event_group_, WIFI_EVENT_SCAN_DONE_BIT);
    }
    selected_ssid_ = std::move(ssid);
    selected_password_ = std::move(password);
    connect_queue_.clear();
    if (was_connected_ || connecting_) {
        ContinueDisconnect();
        return;
    }
    StartSelectedConnection();
}

void WifiStation::ContinueDisconnect() {
    const bool first = disconnect_deadline_us_ == 0;
    if (first) disconnect_deadline_us_ = esp_timer_get_time() + kDisconnectTimeoutUs;
    esp_err_t probe = ESP_OK;
    if (!first) {
        wifi_ap_record_t active = {};
        probe = esp_wifi_sta_get_ap_info(&active);
        // A rejected cancel can leave an older association attempt in flight.
        if (probe == ESP_ERR_WIFI_NOT_CONNECT && (was_connected_ || disconnect_result_ == ESP_OK)) {
            if (was_connected_ && on_disconnected_) on_disconnected_(WIFI_REASON_ASSOC_LEAVE);
            StartSelectedConnection();
            return;
        }
    }
    if (esp_timer_get_time() < disconnect_deadline_us_) {
        // The hosted driver queues this command. Submitting an accepted leave
        // again could disconnect the new network after its join starts.
        if (first || disconnect_result_ != ESP_OK) {
            disconnect_result_ = esp_wifi_disconnect();
            if (disconnect_result_ != ESP_OK)
                ESP_LOGW(TAG, "Leave request for %s: %s", ssid_.c_str(), esp_err_to_name(disconnect_result_));
        }
        if (ArmRetryTimer(kDisconnectCheckUs)) return;
    }
    ESP_LOGW(TAG, "Could not confirm leaving %s for %s (disconnect=%s, AP query=%s)",
             ssid_.c_str(), selected_ssid_.c_str(), esp_err_to_name(disconnect_result_), esp_err_to_name(probe));
    const esp_err_t cause = disconnect_result_ != ESP_OK ? disconnect_result_ :
                            probe != ESP_OK ? probe : ESP_ERR_TIMEOUT;
    RecordJoinFailure(selected_ssid_, WifiJoinFailure::Cause::SwitchFailed, cause, true);
    ClearSelection();
    if (connecting_) (void)ArmRetryTimer(kJoinTimeoutUs);
}

void WifiStation::StartSelectedConnection() {
    if (timer_handle_ != nullptr) (void)esp_timer_stop(timer_handle_);
    retry_deadline_us_ = 0;
    disconnect_deadline_us_ = 0;
    link_ready_ = false;
    xEventGroupClearBits(event_group_, WIFI_EVENT_CONNECTED);
    was_connected_ = false;
    connecting_ = false;
    wifi_config_t wifi_config = {};
    std::memcpy(wifi_config.sta.ssid, selected_ssid_.data(), selected_ssid_.size());
    std::memcpy(wifi_config.sta.password, selected_password_.data(), selected_password_.size());
    {
        std::lock_guard<std::mutex> lock(manual_scan_mutex_);
        if (cached_scan_at_us_ && esp_timer_get_time() - cached_scan_at_us_ < 15000000) {
            const auto ap = std::find_if(cached_scan_results_.begin(), cached_scan_results_.end(),
                [&](const WifiNetwork& network) { return network.ssid == selected_ssid_; });
            if (ap != cached_scan_results_.end()) wifi_config.sta.channel = ap->channel;
        }
    }
    wifi_config.sta.listen_interval = 10;
    const esp_err_t configured = esp_wifi_set_config(WIFI_IF_STA, &wifi_config);
    if (configured != ESP_OK) {
        RecordJoinFailure(selected_ssid_, WifiJoinFailure::Cause::ConfigureFailed, configured, true);
        ESP_LOGW(TAG, "Could not configure selected network: %s", esp_err_to_name(configured));
        ClearSelection();
        StartAutomaticScan();
        return;
    }
    ssid_ = std::move(selected_ssid_);
    {
        std::lock_guard<std::mutex> lock(manual_scan_mutex_);
        active_join_ssid_ = ssid_;
    }
    password_ = std::move(selected_password_);
    reconnect_count_ = 0;
    if (on_connect_) on_connect_(ssid_);
    manual_joining_ = true;
    connecting_ = true;
    const esp_err_t result = esp_wifi_connect();
    if (result == ESP_OK) {
        (void)ArmRetryTimer(kJoinTimeoutUs);
    } else {
        RecordJoinFailure(ssid_, WifiJoinFailure::Cause::StartFailed, result, true);
        ESP_LOGW(TAG, "Could not start selected connection: %s", esp_err_to_name(result));
        connecting_ = false;
        ClearSelection();
        StartAutomaticScan();
    }
}

void WifiStation::HandleRetryTimer() {
    if (retry_deadline_us_ == 0 || esp_timer_get_time() < retry_deadline_us_) return;
    retry_deadline_us_ = 0;
    if (disconnect_deadline_us_) {
        ContinueDisconnect();
        return;
    }
    if (connecting_) {
        RecordJoinFailure(ssid_, link_ready_ ? WifiJoinFailure::Cause::DhcpTimeout :
            WifiJoinFailure::Cause::AssociationTimeout, 0, manual_joining_);
        ESP_LOGW(TAG, "Wi-Fi %s timed out", link_ready_ ? "DHCP" : "association");
        (void)esp_wifi_disconnect();
        connecting_ = false;
        link_ready_ = false;
        ClearSelection();
        if (direct_join_) {
            direct_join_ = false;
            StartAutomaticScan();
        } else if (connect_queue_.empty()) ScheduleScan();
        else (void)ArmRetryTimer(kFallbackDelayUs);
        return;
    }
    if (connect_queue_.empty()) StartAutomaticScan();
    else StartConnect();
}

void WifiStation::Stop() {
    ESP_LOGI(TAG, "Stopping WiFi station");
    
    // Unregister event handlers FIRST to prevent scan done from triggering connect
    if (instance_control_ != nullptr) {
        esp_event_handler_instance_unregister(PXA_WIFI_CONTROL_EVENT,
            ESP_EVENT_ANY_ID, instance_control_);
        instance_control_ = nullptr;
    }
    ClearSelection();
    connecting_ = false;
    link_ready_ = false;
    retry_deadline_us_ = 0;
    ++connect_generation_;
    if (instance_any_id_ != nullptr) {
        esp_event_handler_instance_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, instance_any_id_);
        instance_any_id_ = nullptr;
    }
    if (instance_got_ip_ != nullptr) {
        esp_event_handler_instance_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP, instance_got_ip_);
        instance_got_ip_ = nullptr;
    }

    // Stop timer
    if (timer_handle_ != nullptr) {
        esp_timer_stop(timer_handle_);
        esp_timer_delete(timer_handle_);
        timer_handle_ = nullptr;
    }

    // Now safe to stop scan, disconnect and stop WiFi (no event callbacks will fire)
    esp_wifi_scan_stop();
    esp_wifi_disconnect();
    esp_wifi_stop();

    if (station_netif_ != nullptr) {
        esp_netif_destroy_default_wifi(station_netif_);
        station_netif_ = nullptr;
    }
    
    // Reset was_connected_ flag to prevent stale state from affecting subsequent sessions
    was_connected_ = false;

    // Clear connected bit
    xEventGroupClearBits(event_group_, WIFI_EVENT_CONNECTED);
    
    {
        std::lock_guard<std::mutex> lock(manual_scan_mutex_);
        join_failure_ = {};
        manual_failure_ = false;
        cached_scan_results_.clear();
        cached_scan_at_us_ = scan_deadline_us_ = 0;
    }
    direct_join_ = false;
    // Set stopped event AFTER cleanup is complete to unblock WaitForConnected
    // This ensures no race condition with subsequent WiFi operations
    xEventGroupSetBits(event_group_, WIFI_EVENT_STOPPED);
}

void WifiStation::OnScanBegin(std::function<void()> on_scan_begin) {
    on_scan_begin_ = on_scan_begin;
}

void WifiStation::OnConnect(std::function<void(const std::string& ssid)> on_connect) {
    on_connect_ = on_connect;
}

void WifiStation::OnConnected(std::function<void(const std::string& ssid)> on_connected) {
    on_connected_ = on_connected;
}

void WifiStation::OnDisconnected(std::function<void(int reason)> on_disconnected) {
    on_disconnected_ = on_disconnected;
}

void WifiStation::Start() {
    // Note: esp_netif_init() and esp_wifi_init() should be called once before calling this method
    // WiFi driver is initialized by WifiManager::Initialize() and kept alive
    
    // Clear stopped event bit so WaitForConnected works properly
    // Clear scan done bit so Stop() can wait for scan to complete
    xEventGroupClearBits(event_group_, WIFI_EVENT_STOPPED | WIFI_EVENT_SCAN_DONE_BIT | WIFI_STATION_STARTED_BIT);
    
    // Create the default WiFi station interface
    station_netif_ = esp_netif_create_default_wifi_sta();

    ESP_ERROR_CHECK(esp_event_handler_instance_register(PXA_WIFI_CONTROL_EVENT,
        ESP_EVENT_ANY_ID, &WifiStation::ControlEventHandler, this,
        &instance_control_));

    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT,
                                                        ESP_EVENT_ANY_ID,
                                                        &WifiStation::WifiEventHandler,
                                                        this,
                                                        &instance_any_id_));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT,
                                                        IP_EVENT_STA_GOT_IP,
                                                        &WifiStation::IpEventHandler,
                                                        this,
                                                        &instance_got_ip_));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    // Setup the timer to scan WiFi.
    // skip_unhandled_events = false so the timer can wake the CPU from light
    // sleep on its own; otherwise an idle device that failed to connect would
    // never retry the scan, because esp_timer_get_next_alarm_for_wake_up
    // (components/esp_timer/src/esp_timer.c) excludes timers with this flag
    // from light-sleep wakeup sources.
    esp_timer_create_args_t timer_args = {
        .callback = [](void* arg) {
            auto* station = static_cast<WifiStation*>(arg);
            const ControlRequest request = {station, station->connect_generation_.load()};
            const auto result = esp_event_post(PXA_WIFI_CONTROL_EVENT, kRetryTimer,
                &request, sizeof(request), 0);
            if (result != ESP_OK)
                ESP_LOGW(TAG, "Could not queue Wi-Fi retry: %s", esp_err_to_name(result));
        },
        .arg = this,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "WiFiScanTimer",
        .skip_unhandled_events = false
    };
    ESP_ERROR_CHECK(esp_timer_create(&timer_args, &timer_handle_));
    // STA_START can complete its first scan immediately. Its retry path must
    // already own a timer, including when no saved network is visible yet.
    ESP_ERROR_CHECK(esp_wifi_start());
    if (max_tx_power_ != 0) {
        ESP_ERROR_CHECK(esp_wifi_set_max_tx_power(max_tx_power_));
    }
}

bool WifiStation::WaitForConnected(int timeout_ms) {
    // Wait for either connected or stopped event
    auto bits = xEventGroupWaitBits(event_group_, WIFI_EVENT_CONNECTED | WIFI_EVENT_STOPPED, 
                                    pdFALSE, pdFALSE, timeout_ms / portTICK_PERIOD_MS);
    // Return true only if connected (not if stopped)
    return (bits & WIFI_EVENT_CONNECTED) != 0;
}

void WifiStation::HandleScanResult() {
    uint16_t ap_num = 0;
    if (esp_wifi_scan_get_ap_num(&ap_num) != ESP_OK) {
        ScheduleScan();
        return;
    }
    wifi_ap_record_t *ap_records = (wifi_ap_record_t *)malloc(ap_num * sizeof(wifi_ap_record_t));
    if (ap_num && (ap_records == nullptr ||
        esp_wifi_scan_get_ap_records(&ap_num, ap_records) != ESP_OK)) {
        free(ap_records);
        ScheduleScan();
        return;
    }
    // sort by rssi descending
    if (ap_num > 1) std::sort(ap_records, ap_records + ap_num, [](const wifi_ap_record_t& a, const wifi_ap_record_t& b) {
        return a.rssi > b.rssi;
    });
    {
        std::lock_guard<std::mutex> lock(manual_scan_mutex_);
        cached_scan_at_us_ = esp_timer_get_time();
        cached_scan_results_.clear();
        for (uint16_t i = 0; i < ap_num; ++i) {
            const auto& ap = ap_records[i];
            if (!ap.ssid[0]) continue;
            WifiNetwork network{std::string(reinterpret_cast<const char*>(ap.ssid),
                                strnlen(reinterpret_cast<const char*>(ap.ssid), 32)), ap.rssi, ap.authmode};
            std::memcpy(network.bssid, ap.bssid, sizeof(network.bssid));
            network.channel = ap.primary;
            network.observed_at_us = cached_scan_at_us_;
            cached_scan_results_.push_back(std::move(network));
        }
        scan_succeeded_ = true;
        ESP_LOGI(TAG, "Background scan found %u access points",
                 (unsigned)cached_scan_results_.size());
    }

    // A late scan completion must not reconnect a healthy station or replace
    // the network explicitly selected by a user.
    if (IsConnected() || connecting_.load() || manual_connect_pending_.load()) {
        free(ap_records);
        return;
    }
    // A fresh UI scan may precede an armed background retry. Both scans use
    // this event-loop owner; cancel that retry before choosing a saved AP.
    if (timer_handle_ != nullptr) (void)esp_timer_stop(timer_handle_);
    retry_deadline_us_ = 0;
    connect_queue_.clear();

    const auto ssid_list = SsidManager::GetInstance().GetSsidNames();
    for (int i = 0; i < ap_num; i++) {
        const auto& ap_record = ap_records[i];
        const auto it = std::find_if(ssid_list.begin(), ssid_list.end(), [&](const std::string& ssid) {
            return std::strcmp(reinterpret_cast<const char*>(ap_record.ssid), ssid.c_str()) == 0;
        });
        if (it != ssid_list.end()) {
            if (!remember_bssid_ && std::any_of(connect_queue_.begin(), connect_queue_.end(),
                [&](const WifiApRecord& queued) { return queued.ssid == *it; }))
                continue;
            ESP_LOGI(TAG, "Found AP: %s, BSSID: %02x:%02x:%02x:%02x:%02x:%02x, RSSI: %d, Channel: %d, Authmode: %d",
                (char *)ap_record.ssid, 
                ap_record.bssid[0], ap_record.bssid[1], ap_record.bssid[2],
                ap_record.bssid[3], ap_record.bssid[4], ap_record.bssid[5],
                ap_record.rssi, ap_record.primary, ap_record.authmode);
            WifiApRecord record = {
                .ssid = *it,
                .channel = ap_record.primary,
                .bssid = {0}
            };
            memcpy(record.bssid, ap_record.bssid, 6);
            connect_queue_.push_back(record);
        }
    }
    free(ap_records);

    if (connect_queue_.empty()) {
        ESP_LOGI(TAG, "No AP found, next scan in %d seconds", scan_current_interval_microseconds_ / 1000 / 1000);
        ScheduleScan();
        return;
    }

    // The first saved SSID is the user's default. Try its strongest BSSID
    // first while retaining RSSI order for every remaining candidate.
    const auto preferred = std::find_if(connect_queue_.begin(), connect_queue_.end(),
        [&](const WifiApRecord& ap) { return ap.ssid == ssid_list.front(); });
    if (preferred != connect_queue_.end())
        std::rotate(connect_queue_.begin(), preferred, std::next(preferred));
    std::reverse(connect_queue_.begin(), connect_queue_.end());
    StartConnect();
}

void WifiStation::ScheduleScan() {
    if (timer_handle_ == nullptr || IsConnected() || connecting_ ||
        manual_connect_pending_ || SsidManager::GetInstance().Empty()) return;
    if (ArmRetryTimer(scan_current_interval_microseconds_)) UpdateScanInterval();
}

bool WifiStation::ArmRetryTimer(int64_t delay_us) {
    if (timer_handle_ == nullptr) return false;
    (void)esp_timer_stop(timer_handle_);
    retry_deadline_us_ = esp_timer_get_time() + delay_us;
    const esp_err_t result = esp_timer_start_once(timer_handle_, delay_us);
    if (result == ESP_OK) return true;
    retry_deadline_us_ = 0;
    ESP_LOGW(TAG, "Could not schedule Wi-Fi retry: %s", esp_err_to_name(result));
    return false;
}

esp_err_t WifiStation::StartRadioScan() {
    const int64_t now = esp_timer_get_time();
    {
        std::lock_guard<std::mutex> lock(manual_scan_mutex_);
        if (scan_deadline_us_ > now) return ESP_OK;
        scan_deadline_us_ = now + kScanTimeoutMs * 1000;
        scan_succeeded_ = false;
        xEventGroupClearBits(event_group_, WIFI_EVENT_SCAN_DONE_BIT);
    }
    const esp_err_t result = esp_wifi_scan_start(nullptr, false);
    if (result != ESP_OK) {
        std::lock_guard<std::mutex> lock(manual_scan_mutex_);
        scan_deadline_us_ = 0;
        xEventGroupSetBits(event_group_, WIFI_EVENT_SCAN_DONE_BIT);
    }
    return result;
}

void WifiStation::StartAutomaticScan() {
    if (IsConnected() || connecting_ || manual_connect_pending_ ||
        SsidManager::GetInstance().Empty()) return;
    const auto result = StartRadioScan();
    if (result == ESP_OK) {
        if (on_scan_begin_) on_scan_begin_();
    } else {
        ScheduleScan();
    }
}

void WifiStation::StartConnect() {
    while (!connect_queue_.empty()) {
        const bool started = TrySavedConnection(connect_queue_.back());
        connect_queue_.pop_back();
        if (started) return;
    }
    connecting_ = false;
    ScheduleScan();
}

bool WifiStation::TrySavedConnection(const WifiApRecord& ap_record) {
    std::string saved_password;
    if (!SsidManager::GetInstance().FindPassword(ap_record.ssid, saved_password)) return false;
    ssid_ = ap_record.ssid;
    {
        std::lock_guard<std::mutex> lock(manual_scan_mutex_);
        active_join_ssid_ = ssid_;
    }
    password_ = std::move(saved_password);

    if (on_connect_) {
        on_connect_(ssid_);
    }

    wifi_config_t wifi_config;
    bzero(&wifi_config, sizeof(wifi_config));
    std::memcpy(wifi_config.sta.ssid, ap_record.ssid.data(), std::min(ap_record.ssid.size(),sizeof(wifi_config.sta.ssid)));
    std::memcpy(wifi_config.sta.password, password_.data(), std::min(password_.size(),sizeof(wifi_config.sta.password)));
    // First try the channel we just observed, allowing other BSSIDs for roaming.
    wifi_config.sta.channel = ap_record.channel;
    if (remember_bssid_ && ap_record.channel != 0) {
        memcpy(wifi_config.sta.bssid, ap_record.bssid, 6);
        wifi_config.sta.bssid_set = true;
    }
    wifi_config.sta.listen_interval = 10;
    const esp_err_t configured = esp_wifi_set_config(WIFI_IF_STA, &wifi_config);
    if (configured != ESP_OK) {
        RecordJoinFailure(ssid_, WifiJoinFailure::Cause::ConfigureFailed, configured, false);
        ESP_LOGW(TAG, "Could not configure saved network: %s", esp_err_to_name(configured));
        return false;
    }
    reconnect_count_ = 0;
    connecting_ = true;
    link_ready_ = false;
    const esp_err_t result = esp_wifi_connect();
    if (result != ESP_OK) {
        RecordJoinFailure(ssid_, WifiJoinFailure::Cause::StartFailed, result, false);
        ESP_LOGW(TAG, "Could not start saved connection: %s", esp_err_to_name(result));
        return false;
    }
    (void)ArmRetryTimer(kJoinTimeoutUs);
    return true;
}

int8_t WifiStation::GetRssi() {
    // Check if connected first
    if (!IsConnected()) {
        return 0;  // Return 0 if not connected
    }
    
    // Get station info
    wifi_ap_record_t ap_info;
    esp_err_t err = esp_wifi_sta_get_ap_info(&ap_info);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Failed to get AP info: %s (0x%x)", esp_err_to_name(err), unsigned(err));
        if (err == ESP_ERR_WIFI_NOT_CONNECT && !manual_connect_pending_) {
            // RSSI is already sampled on a five-second cadence. Confirm on the
            // event loop before allowing normal link recovery to change state.
            ControlRequest check{this, connect_generation_.load()};
            (void)esp_event_post(PXA_WIFI_CONTROL_EVENT, kCheckLink, &check, sizeof(check), 0);
        }
        return 0;
    }
    return ap_info.rssi;
}

uint8_t WifiStation::GetChannel() {
    // Check if connected first
    if (!IsConnected()) {
        return 0;  // Return 0 if not connected
    }
    
    // Get station info
    wifi_ap_record_t ap_info;
    esp_err_t err = esp_wifi_sta_get_ap_info(&ap_info);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Failed to get AP info: %s", esp_err_to_name(err));
        return 0;
    }
    return ap_info.primary;
}

bool WifiStation::IsConnected() {
    return xEventGroupGetBits(event_group_) & WIFI_EVENT_CONNECTED;
}

void WifiStation::SetScanIntervalRange(int min_interval_seconds, int max_interval_seconds) {
    scan_min_interval_microseconds_ = min_interval_seconds * 1000 * 1000;
    scan_max_interval_microseconds_ = max_interval_seconds * 1000 * 1000;
    scan_current_interval_microseconds_ = scan_min_interval_microseconds_;
}

void WifiStation::SetPowerSaveLevel(WifiPowerSaveLevel level) {
    wifi_ps_type_t ps_type;
    switch (level) {
        case WifiPowerSaveLevel::LOW_POWER:
            ps_type = WIFI_PS_MAX_MODEM;  // Maximum power saving
            ESP_LOGI(TAG, "Setting WiFi power save level: LOW_POWER (MAX_MODEM)");
            break;
        case WifiPowerSaveLevel::BALANCED:
            ps_type = WIFI_PS_MIN_MODEM;  // Minimum power saving
            ESP_LOGI(TAG, "Setting WiFi power save level: BALANCED (MIN_MODEM)");
            break;
        case WifiPowerSaveLevel::PERFORMANCE:
        default:
            ps_type = WIFI_PS_NONE;       // No power saving
            ESP_LOGI(TAG, "Setting WiFi power save level: PERFORMANCE (NONE)");
            break;
    }
    ESP_ERROR_CHECK(esp_wifi_set_ps(ps_type));
}

void WifiStation::UpdateScanInterval() {
    // Apply exponential backoff: double the interval, up to max
    if (scan_current_interval_microseconds_ < scan_max_interval_microseconds_) {
        scan_current_interval_microseconds_ *= 2;
        if (scan_current_interval_microseconds_ > scan_max_interval_microseconds_) {
            scan_current_interval_microseconds_ = scan_max_interval_microseconds_;
        }
    }
}

// Static event handler functions
void WifiStation::WifiEventHandler(void* arg, esp_event_base_t event_base, int32_t event_id, void* event_data) {
    auto* this_ = static_cast<WifiStation*>(arg);
    if (event_id == WIFI_EVENT_STA_START) {
        const auto saved = SsidManager::GetInstance().GetSsidNames();
        if (!saved.empty() && !this_->remember_bssid_ && !this_->manual_connect_pending_ &&
            !this_->connecting_ && !this_->IsConnected()) {
            // The first saved SSID is the preferred network, including hidden APs.
            this_->direct_join_ = this_->TrySavedConnection({saved.front(), 0, {}});
            if (this_->direct_join_) {
                (void)this_->ArmRetryTimer(kPreferredAssociationTimeoutUs);
                xEventGroupSetBits(this_->event_group_, WIFI_STATION_STARTED_BIT);
                return;
            }
            this_->connecting_ = false;
        }
        this_->StartAutomaticScan();
        xEventGroupSetBits(this_->event_group_, WIFI_STATION_STARTED_BIT);
    } else if (event_id == WIFI_EVENT_SCAN_DONE) {
        // Consume the driver's AP records exactly once. A settings refresh
        // receives the cached list after saved-network selection/retry has
        // run, so it cannot swallow an automatic scan's completion.
        const auto* scan = static_cast<const wifi_event_sta_scan_done_t*>(event_data);
        if (scan == nullptr || scan->status == 0) this_->HandleScanResult();
        else this_->ScheduleScan();
        {
            std::lock_guard<std::mutex> lock(this_->manual_scan_mutex_);
            this_->scan_deadline_us_ = 0;
            xEventGroupSetBits(this_->event_group_, WIFI_EVENT_SCAN_DONE_BIT);
        }
    } else if (event_id == WIFI_EVENT_STA_DISCONNECTED) {
        auto* event = static_cast<const wifi_event_sta_disconnected_t*>(event_data);
        if (!event) return;
        // A delayed leave for the old AP can arrive after the next join starts.
        if (event->ssid_len && (event->ssid_len != this_->ssid_.size() ||
            std::memcmp(event->ssid, this_->ssid_.data(), event->ssid_len) != 0)) return;
        xEventGroupClearBits(this_->event_group_, WIFI_EVENT_CONNECTED);
        {
            std::lock_guard<std::mutex> lock(this_->manual_scan_mutex_);
            this_->association_ = {};
            this_->association_used_password_ = false;
        }
        
        // Notify disconnected callback only once when transitioning from connected to disconnected
        bool was_connected = this_->was_connected_;
        this_->was_connected_ = false;
        ESP_LOGI(TAG, "WiFi disconnected, reason: %d", event->reason);
        if (was_connected && this_->on_disconnected_) {
            this_->on_disconnected_(event->reason);
        }

        this_->link_ready_ = false;
        if (this_->disconnect_deadline_us_) {
            this_->StartSelectedConnection();
            return;
        }
        if (this_->manual_connect_pending_ && !this_->manual_joining_) {
            this_->connecting_ = false;
            return;
        }
        if (!was_connected && !this_->connecting_) return;
        if (this_->direct_join_) {
            this_->RecordJoinFailure(this_->ssid_, WifiJoinFailure::Cause::Disconnected, event->reason, false);
            this_->direct_join_ = false;
            this_->connecting_ = false;
            if (this_->timer_handle_) (void)esp_timer_stop(this_->timer_handle_);
            this_->retry_deadline_us_ = 0;
            this_->StartAutomaticScan();
            return;
        }
        const bool unlikely_to_recover = event->reason == WIFI_REASON_NO_AP_FOUND ||
                                          event->reason == WIFI_REASON_AUTH_FAIL;
        const int retry_limit = unlikely_to_recover ? 1 : MAX_RECONNECT_COUNT;
        if (this_->reconnect_count_ < retry_limit) {
            // GOT_IP clears this flag. A reconnect from a healthy link must
            // set it again, or its next failure is mistaken for an idle event.
            this_->connecting_ = true;
            const esp_err_t result = esp_wifi_connect();
            if (result != ESP_OK) {
                this_->RecordJoinFailure(this_->ssid_, WifiJoinFailure::Cause::StartFailed, result, this_->manual_joining_);
                ESP_LOGW(TAG, "Could not restart connection: %s", esp_err_to_name(result));
                this_->connecting_ = false;
                this_->ClearSelection();
                this_->StartConnect();
                return;
            }
            this_->reconnect_count_++;
            if (was_connected) (void)this_->ArmRetryTimer(kJoinTimeoutUs);
            ESP_LOGI(TAG, "Reconnecting %s (attempt %d / %d)", this_->ssid_.c_str(), this_->reconnect_count_, MAX_RECONNECT_COUNT);
            return;
        }

        const bool manual = this_->manual_connect_pending_;
        this_->RecordJoinFailure(this_->ssid_, WifiJoinFailure::Cause::Disconnected,
                                 event->reason, this_->manual_joining_);
        this_->ClearSelection();
        this_->connecting_ = false;
        if (!this_->connect_queue_.empty()) {
            this_->StartConnect();
            return;
        }
        
        ESP_LOGI(TAG, "No more AP to connect, next scan in %d seconds", 
                 this_->scan_current_interval_microseconds_ / 1000 / 1000);
        if (manual) this_->StartAutomaticScan();
        else this_->ScheduleScan();
    } else if (event_id == WIFI_EVENT_STA_CONNECTED) {
        if (this_->connecting_ && !this_->disconnect_deadline_us_ && event_data != nullptr) {
            const auto* event = static_cast<const wifi_event_sta_connected_t*>(event_data);
            if (event->ssid_len == this_->ssid_.size() &&
                std::memcmp(event->ssid, this_->ssid_.data(), event->ssid_len) == 0) {
                this_->link_ready_ = true;
                // Once associated, allow the normal DHCP timeout.
                if (this_->direct_join_) (void)this_->ArmRetryTimer(kJoinTimeoutUs);
                std::lock_guard<std::mutex> lock(this_->manual_scan_mutex_);
                this_->association_ = *event;
                this_->association_used_password_ = !this_->password_.empty();
            }
        }
    }
}

void WifiStation::IpEventHandler(void* arg, esp_event_base_t event_base, int32_t event_id, void* event_data) {
    auto* this_ = static_cast<WifiStation*>(arg);
    // DHCP for the old link cannot finish a new association.
    if (this_->disconnect_deadline_us_ ||
        (this_->connecting_ && !this_->link_ready_)) return;
    if (!this_->connecting_ && !this_->was_connected_) return;
    auto* event = static_cast<ip_event_got_ip_t*>(event_data);

    char ip_address[16];
    esp_ip4addr_ntoa(&event->ip_info.ip, ip_address, sizeof(ip_address));
    this_->ip_address_ = ip_address;
    ESP_LOGI(TAG, "Got IP: %s", this_->ip_address_.c_str());
    
    if (this_->manual_joining_)
        SsidManager::GetInstance().SetDefaultSsid(this_->ssid_, this_->password_);
    {
        std::lock_guard<std::mutex> lock(this_->manual_scan_mutex_);
        if (!this_->manual_failure_ || this_->ssid_ == this_->join_failure_.ssid) {
            this_->join_failure_ = {};
            this_->manual_failure_ = false;
        }
    }
    xEventGroupSetBits(this_->event_group_, WIFI_EVENT_CONNECTED);
    if (this_->manual_joining_) this_->ClearSelection();
    if (this_->timer_handle_ != nullptr) (void)esp_timer_stop(this_->timer_handle_);
    this_->retry_deadline_us_ = 0;
    this_->connecting_ = false;
    this_->direct_join_ = false;
    this_->was_connected_ = true;  // Mark as connected for disconnect notification
    if (this_->on_connected_) {
        this_->on_connected_(this_->ssid_);
    }
    this_->connect_queue_.clear();
    this_->reconnect_count_ = 0;
    
    // Reset scan interval to minimum for fast reconnect if disconnected later
    this_->scan_current_interval_microseconds_ = this_->scan_min_interval_microseconds_;
}

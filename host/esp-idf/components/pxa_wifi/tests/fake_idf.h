// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstring>
#include <deque>
#include <map>
#include <string>
#include <vector>

using esp_err_t = int;
constexpr int ESP_ERR_WIFI_NOT_STARTED = 5;
constexpr int ESP_OK = 0, ESP_FAIL = -1, ESP_ERR_INVALID_STATE = 1, ESP_ERR_NVS_NOT_FOUND = 2,
              ESP_ERR_WIFI_NOT_CONNECT = 3, ESP_ERR_TIMEOUT = 4;
#define ESP_LOGW(...) ((void)0)
#define ESP_LOGE(...) ((void)0)
using nvs_handle_t = int;
constexpr int NVS_READONLY = 0, NVS_READWRITE = 1;
using Bytes = std::vector<uint8_t>;
inline std::map<std::string, Bytes> storage, edits;
inline bool fail_open, fail_commit, fail_set;
inline int writes = 0, commits = 0;
inline int nvs_open(const char* name, int, int* handle) {
    assert(!strcmp(name, "wifi"));
    if (fail_open)
        return ESP_FAIL;
    *handle = 1;
    return ESP_OK;
}
inline void nvs_close(int) {
    edits.clear();
}
inline int nvs_commit(int) {
    if (fail_commit)
        return ESP_FAIL;
    ++commits;
    for (auto& [key, value] : edits) {
        if (value.empty())
            storage.erase(key);
        else
            storage[key] = value;
    }
    edits.clear();
    return ESP_OK;
}
inline int nvs_set_blob(int, const char* key, const void* src, size_t len) {
    if (fail_set)
        return ESP_FAIL;
    ++writes;
    auto p = static_cast<const uint8_t*>(src);
    edits[key] = Bytes(p, p + len);
    return ESP_OK;
}
inline int nvs_erase_key(int, const char* key) {
    if (!storage.count(key))
        return ESP_ERR_NVS_NOT_FOUND;
    edits[key] = {};
    return ESP_OK;
}
inline int nvs_get_blob(int, const char* key, void* dst, size_t* len) {
    if (!storage.count(key))
        return ESP_ERR_NVS_NOT_FOUND;
    auto& bytes = storage[key];
    if (bytes.size() > *len)
        return ESP_FAIL;
    *len = bytes.size();
    memcpy(dst, bytes.data(), *len);
    return ESP_OK;
}
inline int nvs_get_str(int h, const char* key, char* dst, size_t* len) {
    return nvs_get_blob(h, key, dst, len);
}
inline void legacy(const char* key, const char* value) {
    storage[key] = Bytes(value, value + strlen(value) + 1);
}

using esp_event_base_t = const char*;
using Handler = void (*)(void*, esp_event_base_t, int32_t, void*);
struct Registration {
    int32_t id;
    Handler handler;
    void* context;
};
using esp_event_handler_instance_t = Registration*;
constexpr int ESP_EVENT_ANY_ID = -1, WIFI_EVENT_STA_START = 1, WIFI_EVENT_STA_CONNECTED = 2,
              WIFI_EVENT_STA_DISCONNECTED = 3, WIFI_EVENT_SCAN_DONE = 4, IP_EVENT_STA_GOT_IP = 5;
#define ESP_EVENT_DEFINE_BASE(sym) const char* sym = #sym
inline const char* WIFI_EVENT = "WIFI";
inline const char* IP_EVENT = "IP";
inline std::map<esp_event_base_t, Registration> listeners;
inline int esp_event_loop_create_default() {
    return ESP_OK;
}
inline int esp_event_handler_instance_register(esp_event_base_t b, int id, Handler h, void* ctx,
                                               Registration** r) {
    listeners[b] = {id, h, ctx};
    *r = &listeners[b];
    return ESP_OK;
}
inline int esp_event_handler_instance_unregister(esp_event_base_t b, int, Registration*) {
    listeners.erase(b);
    return ESP_OK;
}
struct Message {
    esp_event_base_t base;
    int id;
    Bytes data;
};
inline std::deque<Message> queue;
inline bool full = false;
inline int esp_event_post(esp_event_base_t b, int id, const void* data, size_t n, int) {
    if (full)
        return ESP_FAIL;
    queue.push_back({b, id, Bytes(n)});
    if (n)
        memcpy(queue.back().data.data(), data, n);
    return ESP_OK;
}
inline void emit(esp_event_base_t b, int id, void* data = nullptr) {
    const auto& r = listeners.at(b);
    if (r.id == ESP_EVENT_ANY_ID || r.id == id)
        r.handler(r.context, b, id, data);
}
inline void drain() {
    unsigned budget = 100;
    while (!queue.empty()) {
        assert(budget--);
        auto message = std::move(queue.front());
        queue.pop_front();
        emit(message.base, message.id, message.data.data());
    }
}
struct esp_timer_create_args_t {
    const char* name;
    void* arg;
    void (*callback)(void*);
};
using esp_timer_handle_t = esp_timer_create_args_t*;
inline esp_timer_create_args_t timer;
inline int64_t now = 1, delay = 0;
inline int64_t esp_timer_get_time() {
    return now;
}
inline int esp_timer_create(esp_timer_handle_t in, esp_timer_handle_t* out) {
    timer = *in;
    *out = &timer;
    return ESP_OK;
}
inline int esp_timer_stop(esp_timer_handle_t) {
    delay = 0;
    return ESP_OK;
}
inline int esp_timer_delete(esp_timer_handle_t) {
    return ESP_OK;
}
inline int esp_timer_start_once(esp_timer_handle_t, int64_t n) {
    delay = n;
    return ESP_OK;
}
inline void expire() {
    assert(delay > 0);
    now += delay;
    delay = 0;
    timer.callback(timer.arg);
    drain();
}

using wifi_auth_mode_t = int;
constexpr int WIFI_REASON_HANDSHAKE_TIMEOUT = 204, WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT = 15;
constexpr int WIFI_REASON_AUTH_EXPIRE = 2, WIFI_ALL_CHANNEL_SCAN = 1, WIFI_CONNECT_AP_BY_SIGNAL = 0;
constexpr int WIFI_MODE_STA = 1, WIFI_MODE_AP = 2, WIFI_IF_STA = 3, WIFI_IF_AP = 4,
              WIFI_REASON_NO_AP_FOUND = 201, WIFI_AUTH_MAX = 20, WIFI_AUTH_OPEN = 0;
struct wifi_init_config_t {
    bool nvs_enable;
};
#define WIFI_INIT_CONFIG_DEFAULT()                                                                           \
    wifi_init_config_t {                                                                                     \
        true                                                                                                 \
    }
struct wifi_config_t {
    struct {
        uint8_t ssid[32], password[64], channel;
        int listen_interval, scan_method, sort_method;
        uint8_t failure_retry_cnt;
    } sta;
    struct {
        uint8_t ssid[32], ssid_len, channel, max_connection;
        int authmode;
    } ap;
};
struct wifi_ap_record_t {
    uint8_t ssid[33], bssid[6], primary;
    int8_t rssi;
    int authmode;
};
struct wifi_event_sta_connected_t {
    uint8_t ssid[32], ssid_len, bssid[6], channel;
    int authmode;
};
struct wifi_event_sta_disconnected_t {
    uint8_t ssid[32], ssid_len;
    int reason;
};
struct wifi_event_sta_scan_done_t {
    int status;
};
struct esp_netif_t {};
struct ip_event_got_ip_t {
    esp_netif_t* esp_netif;
    struct {
        struct {
            uint32_t addr;
        } ip;
    } ip_info;
};
inline esp_netif_t sta, ap;
inline int esp_netif_init() {
    return ESP_OK;
}
inline esp_netif_t* esp_netif_create_default_wifi_sta() {
    return &sta;
}
inline esp_netif_t* esp_netif_create_default_wifi_ap() {
    return &ap;
}
inline void esp_netif_destroy_default_wifi(esp_netif_t*) {
}
inline int mode, joins, scans, reads, samples, leaves;
inline int join_error, scan_error, config_error, query_error;
inline bool linked, running;
inline wifi_config_t configured;
inline wifi_ap_record_t current;
inline std::vector<wifi_ap_record_t> visible;
inline int esp_wifi_init(const wifi_init_config_t* cfg) {
    assert(!cfg->nvs_enable);
    return ESP_OK;
}
inline int esp_wifi_deinit() {
    return ESP_OK;
}
inline int esp_wifi_set_mode(int m) {
    assert(!running);
    mode = m;
    return ESP_OK;
}
inline int esp_wifi_get_mac(int, uint8_t* mac) {
    mac[5] = 9;
    return ESP_OK;
}
inline int esp_wifi_start() {
    running = true;
    return ESP_OK;
}
inline int stop_error;
inline int esp_wifi_stop() {
    if (stop_error)
        return stop_error;
    running = linked = false;
    return ESP_OK;
}
inline int esp_wifi_connect() {
    ++joins;
    return join_error;
}
inline int esp_wifi_disconnect() {
    ++leaves;
    return ESP_OK;
}
inline int esp_wifi_set_config(int, const wifi_config_t* c) {
    assert(!linked);
    configured = *c;
    return config_error;
}
inline int esp_wifi_sta_get_ap_info(wifi_ap_record_t* out) {
    ++samples;
    if (query_error)
        return query_error;
    if (!linked)
        return ESP_ERR_WIFI_NOT_CONNECT;
    *out = current;
    return ESP_OK;
}
struct wifi_scan_config_t {
    uint8_t *ssid, *bssid, channel;
    bool show_hidden;
};
inline int esp_wifi_scan_start(const wifi_scan_config_t* config, bool) {
    assert(config && config->show_hidden && !config->ssid && !config->bssid && !config->channel);
    ++scans;
    return scan_error;
}
inline int esp_wifi_scan_stop() {
    return ESP_OK;
}
inline int esp_wifi_clear_ap_list() {
    return ESP_OK;
}
inline int esp_wifi_scan_get_ap_num(uint16_t* n) {
    *n = visible.size();
    return ESP_OK;
}
inline int esp_wifi_scan_get_ap_records(uint16_t* n, wifi_ap_record_t* rows) {
    ++reads;
    assert(*n <= visible.size());
    std::copy_n(visible.begin(), *n, rows);
    return ESP_OK;
}

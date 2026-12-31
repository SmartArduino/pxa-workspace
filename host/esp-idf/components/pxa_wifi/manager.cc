// SPDX-License-Identifier: Apache-2.0
#include "pxa_wifi/manager.h"
#include "portal.h"
#include <esp_event.h>
#include <esp_log.h>
#include <esp_netif.h>
#include <esp_timer.h>
#include <esp_wifi_default.h>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <new>
#include <utility>

ESP_EVENT_DEFINE_BASE(PXA_WIFI_COMMAND);

namespace pxa_wifi {
namespace {
constexpr int64_t second = 1000000;
constexpr int64_t cache_lifetime = 15 * second;
// Valid scan cursors include capacity + 1 after the last AP was attempted.
constexpr size_t directed_join = SIZE_MAX;
enum Command { SetMode, Join, Survey, Timeout, Provision, CheckLink, Reevaluate, Advance };
enum class Mode { Off, Station, Portal };
enum class Phase { Stopped, Starting, Idle, RetryAssociation, Associating, Dhcp, Online, Leaving };
using Cause = JoinFailure::Cause;
struct Submission {
    uint32_t session;
    Credentials credentials;
};
bool Post(Command id, const void* data = nullptr, size_t size = 0) {
    return esp_event_post(PXA_WIFI_COMMAND, id, data, size, 0) == ESP_OK;
}
bool Submit(uint32_t session, const Credentials& credentials) {
    // The server must never wait for the radio lock: its owner may be
    // stopping HTTP and waiting for this request to finish.
    Submission request{session, credentials};
    bool sent = Post(Provision, &request, sizeof(request));
    request.credentials.Clear();
    return sent;
}
bool Matches(const uint8_t* ssid, size_t length, const char* name) {
    return length <= 32 && strlen(name) == length && !memcmp(ssid, name, length);
}
bool HasMac(const uint8_t* mac) {
    static const uint8_t zero[6]{};
    return memcmp(mac, zero, 6) != 0;
}

struct Radio {
    std::mutex lock;
    Profiles profiles;
    std::function<void(Event)> callback;
    bool ready = false, picker = false, persist = true, switching = false;
    char prefix[28]{};
    esp_netif_t* sta = nullptr;
    esp_netif_t* ap = nullptr;
    esp_timer_handle_t timer = nullptr;
    esp_event_handler_instance_t commands = nullptr, wifi_events = nullptr, ip_events = nullptr;
    Mode mode = Mode::Off, desired = Mode::Off;
    Phase phase = Phase::Stopped;
    uint32_t session = 0;
    int64_t deadline = 0, leave_limit = 0;
    unsigned backoff = 5, attempts = 0;
    bool manual = false, from_portal = false, queued = false, saved = false;
    bool link = false, disconnect_sent = false, protected_network = false;
    Credentials target, request;
    JoinFailure failure;
    ConnectedAp connected;
    int64_t sample_at = 0;
    Snapshot snapshot;
    uint32_t sequence = 0, pending = 0, completed = 0;
    bool scanning = false, scan_needed = false;
    size_t next_candidate = directed_join;
    bool hidden_seen = false; // The last scan had an access point without a name.
    bool resume_candidates = false;
    char skip[33]{};

    static void Dispatch(void*, esp_event_base_t, int32_t, void*);
    void Handle(esp_event_base_t, int32_t, void*);
    void Arm(int64_t delay);
    void Expire();
    void Switch(Mode next, bool restart = false);
    void Start();
    void Accept();
    void Leave();
    void AfterLeave();
    void JoinTarget();
    void Failed(Cause reason, int code = 0);
    void Lost(int reason);
    void GotIp();
    void PollScan();
    void StartScan();
    void FinishScan(bool success);
    void CancelScan();
    void Next();
    void Retry();
    void Sample();
    void AddScanDetails(ConnectedAp& details) const;
    bool Select(Mode next);
};
Radio radio;

void Radio::Arm(int64_t delay) {
    esp_timer_stop(timer);
    deadline = delay ? esp_timer_get_time() + delay : 0;
    if (delay && esp_timer_start_once(timer, delay) != ESP_OK)
        ESP_LOGE("pxa_wifi", "Cannot arm Wi-Fi timeout");
}

// All driver transitions are serialized on the default ESP event loop.
// Call board code only after releasing the lock (status callbacks re-enter).
void Radio::Dispatch(void* ctx, esp_event_base_t base, int32_t id, void* data) {
    auto& self = *static_cast<Radio*>(ctx);
    std::unique_lock<std::mutex> guard(self.lock);
    if (!self.ready)
        return;
    const bool was_online = self.link;
    const bool was_ap = self.mode == Mode::Portal;
    self.Handle(base, id, data);
    const bool online = self.link;
    const bool is_ap = self.mode == Mode::Portal;
    if ((online == was_online && was_ap == is_ap) || !self.callback)
        return;
    auto callback = self.callback;
    guard.unlock();
    if (was_online && !online)
        callback(Event::Disconnected);
    if (was_ap && !is_ap)
        callback(Event::ConfigModeExit);
    if (!was_ap && is_ap)
        callback(Event::ConfigModeEnter);
    if (!was_online && online)
        callback(Event::Connected);
}

bool Radio::Select(Mode next) {
    if (!ready)
        return false;
    if (desired == next)
        return true;
    // Cancel work from the old generation even when off/on is coalesced
    // before the event loop runs. Work queued after the new start survives.
    if (next != Mode::Station) {
        queued = from_portal = false;
        request.Clear();
        pending = completed = 0;
        scan_needed = false;
    }
    desired = next;
    switching = true;
    if (!Post(SetMode))
        Arm(50000);
    return true;
}

void Radio::Switch(Mode next, bool restart) {
    if (mode == next && !restart)
        return;
    ++session;
    Arm(0);
    if (next != Mode::Station)
        CancelScan();
    else if (scanning) {
        esp_wifi_scan_stop();
        esp_wifi_clear_ap_list();
        scanning = false;
    }
    if (mode == Mode::Portal)
        StopPortal();
    if (mode != Mode::Off) {
        const auto stopped = esp_wifi_stop();
        if (stopped != ESP_OK && stopped != ESP_ERR_WIFI_NOT_STARTED) {
            // The P4 transport may still own the previous interface.
            // Never change modes or free its netif until it has stopped.
            switching = true;
            desired = next;
            Arm(second);
            return;
        }
    }
    if (ap) {
        esp_netif_destroy_default_wifi(ap);
        ap = nullptr;
    }
    phase = Phase::Stopped;
    mode = Mode::Off;
    link = manual = false;
    target.Clear();
    snapshot.reset();
    completed = 0;
    failure = {};
    backoff = 5;
    skip[0] = 0;
    resume_candidates = false;
    next_candidate = directed_join;
    if (next != Mode::Station) {
        queued = from_portal = false;
        request.Clear();
    }
    if (next == Mode::Off)
        return;
    if (next == Mode::Station) {
        if (sta && esp_wifi_set_mode(WIFI_MODE_STA) == ESP_OK && esp_wifi_start() == ESP_OK) {
            mode = next;
            phase = Phase::Starting;
            Arm(10 * second);
            return;
        }
    } else {
        // Both P4 modules require exclusive modes. Keep the AP network
        // interface and HTTP server out of the normal station path.
        ap = esp_netif_create_default_wifi_ap();
        wifi_config_t cfg{};
        uint8_t mac[6]{};
        if (ap && esp_wifi_set_mode(WIFI_MODE_AP) == ESP_OK && esp_wifi_get_mac(WIFI_IF_AP, mac) == ESP_OK) {
            cfg.ap.ssid_len = snprintf(reinterpret_cast<char*>(cfg.ap.ssid), sizeof(cfg.ap.ssid),
                                       "%.26s-%02X%02X", prefix, mac[4], mac[5]);
            cfg.ap.channel = 1;
            cfg.ap.authmode = WIFI_AUTH_OPEN;
            cfg.ap.max_connection = 1;
            if (esp_wifi_set_config(WIFI_IF_AP, &cfg) == ESP_OK && esp_wifi_start() == ESP_OK) {
                if (StartPortal(session, Submit)) {
                    mode = next;
                    Arm(300 * second);
                    return;
                }
                esp_wifi_stop();
            }
        }
        if (ap)
            esp_netif_destroy_default_wifi(ap);
        ap = nullptr;
    }
    desired = Mode::Off;
    CancelScan();
    queued = from_portal = false;
    request.Clear();
    ESP_LOGW("pxa_wifi", "Could not start radio mode");
}

void Radio::Start() {
    phase = Phase::Idle;
    Arm(0);
    if (queued) {
        Accept();
        return;
    }
    // Fast path: the driver can use a directed join, including hidden SSIDs.
    // Only search all surrounding networks after the preferred one fails.
    if (profiles.Count() && profiles.Lookup(profiles.Name(0), target)) {
        attempts = 0;
        next_candidate = directed_join;
        JoinTarget();
    } else if (profiles.Count() || scan_needed)
        StartScan();
}

void Radio::Accept() {
    if (!queued || phase == Phase::Starting)
        return;
    queued = false;
    if (saved && !profiles.Lookup(request.ssid, request)) {
        failure = {Cause::CredentialsMissing, 0, {}};
        memcpy(failure.ssid, request.ssid, sizeof(failure.ssid));
        request.Clear();
        if (phase == Phase::Idle && !scanning)
            Retry();
        return;
    }
    if (link && phase == Phase::Online && !strcmp(request.ssid, target.ssid)) {
        request.Clear();
        return;
    }
    if (scanning)
        CancelScan();
    // Keep the previous link snapshot until the driver actually leaves.
    const bool busy = link || phase == Phase::Associating || phase == Phase::Dhcp;
    target = request;
    request.Clear();
    attempts = 0;
    manual = true;
    if (busy)
        Leave();
    else
        JoinTarget();
}

void Radio::Leave() {
    phase = Phase::Leaving;
    leave_limit = esp_timer_get_time() + 12 * second;
    const auto err = esp_wifi_disconnect();
    if (err == ESP_ERR_WIFI_NOT_CONNECT) {
        AfterLeave();
        return;
    }
    disconnect_sent = err == ESP_OK;
    Arm(2 * second);
}
void Radio::AfterLeave() {
    link = false;
    phase = Phase::Idle;
    if (target.ssid[0])
        JoinTarget();
    else if (from_portal)
        Switch(desired = Mode::Portal);
    else if (resume_candidates) {
        resume_candidates = false;
        Next();
    } else if (profiles.Count() || scan_needed)
        StartScan();
    else
        Arm(0);
}

void Radio::JoinTarget() {
    protected_network = target.password[0] != 0;
    wifi_config_t cfg{};
    memcpy(cfg.sta.ssid, target.ssid, sizeof(cfg.sta.ssid));
    memcpy(cfg.sta.password, target.password, sizeof(cfg.sta.password));
    cfg.sta.listen_interval = 10;
    // For explicit joins, rank same-name APs by RSSI and tolerate one
    // missed exchange before the driver moves to a weaker AP.
    if (manual) {
        cfg.sta.scan_method = WIFI_ALL_CHANNEL_SCAN;
        cfg.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
        cfg.sta.failure_retry_cnt = 1;
    }
    if (phase != Phase::RetryAssociation && snapshot &&
        esp_timer_get_time() - snapshot->observed_at_us < cache_lifetime) {
        for (size_t i = 0; i < snapshot->count; ++i)
            if (!strcmp(snapshot->rows[i].ssid, target.ssid)) {
                cfg.sta.channel = snapshot->rows[i].channel;
                break;
            }
    }
    auto err = esp_wifi_set_config(WIFI_IF_STA, &cfg);
    if (err != ESP_OK) {
        Failed(Cause::ConfigureFailed, err);
        return;
    }
    phase = Phase::Associating;
    err = esp_wifi_connect();
    if (err != ESP_OK) {
        Failed(Cause::StartFailed, err);
        return;
    }
    Arm((manual ? 30 : 12) * second);
}

void Radio::Failed(Cause reason, int code) {
    const bool timed_out = reason == Cause::DhcpTimeout || reason == Cause::AssociationTimeout;
    if (manual || failure.cause == Cause::None) {
        failure = {reason, code, {}};
        memcpy(failure.ssid, target.ssid, sizeof(failure.ssid));
    }
    if (manual || next_candidate == directed_join)
        memcpy(skip, target.ssid, sizeof(skip));
    target.Clear();
    const bool selected = manual;
    manual = false;
    if (timed_out) {
        resume_candidates = !selected && next_candidate != directed_join;
        Leave();
        return;
    }
    phase = Phase::Idle;
    if (from_portal) {
        Switch(desired = Mode::Portal);
        return;
    }
    if (selected || next_candidate == directed_join) {
        if (profiles.Count() || scan_needed)
            StartScan();
        else
            Arm(0);
    } else if (!Post(Advance))
        Retry();
}

void Radio::Lost(int reason) {
    if (phase == Phase::Leaving) {
        AfterLeave();
        return;
    }
    if (!target.ssid[0])
        return;
    if (phase != Phase::Associating && phase != Phase::Dhcp && phase != Phase::Online)
        return;
    if (scanning)
        CancelScan();
    if (link) {
        link = false;
        attempts = 0;
        next_candidate = directed_join;
    }
    if (manual)
        ESP_LOGW("pxa_wifi", "Join disconnected: reason=%d attempt=%u", reason, attempts + 1);
    if (attempts++ == 0) {
        if (manual && phase == Phase::Associating &&
            (reason == WIFI_REASON_AUTH_EXPIRE ||
             reason == WIFI_REASON_HANDSHAKE_TIMEOUT || reason == WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT)) {
            // Let the old authentication exchange settle without blocking
            // the event loop. Only a pending manual join still owns a password.
            phase = Phase::RetryAssociation;
            Arm(350000);
            return;
        }
        phase = Phase::Associating;
        const auto err = esp_wifi_connect();
        if (err == ESP_OK) {
            Arm(12 * second);
            return;
        }
        Failed(Cause::StartFailed, err);
    } else
        Failed(Cause::Disconnected, reason);
}

void Radio::GotIp() {
    if (phase != Phase::Dhcp)
        return;
    Arm(0);
    link = true;
    phase = Phase::Online;
    if (manual && persist && !profiles.Prefer(target))
        ESP_LOGW("pxa_wifi", "Connected, could not persist network");
    if (manual || !strcmp(failure.ssid, target.ssid))
        failure = {};
    manual = from_portal = false;
    connected.used_password = protected_network;
    memset(target.password, 0, sizeof(target.password));
    sample_at = 0;
    backoff = 5;
    skip[0] = 0;
    PollScan();
}

void Radio::Sample() {
    const auto now = esp_timer_get_time();
    if (!link || (sample_at && now - sample_at < 5 * second))
        return;
    sample_at = now;
    wifi_ap_record_t ap{};
    auto err = esp_wifi_sta_get_ap_info(&ap);
    if (err == ESP_ERR_WIFI_NOT_CONNECT) {
        Post(CheckLink);
        return;
    }
    if (err != ESP_OK)
        return;
    auto& record = connected.record;
    if (ap.rssi < 0)
        record.rssi = ap.rssi;
    if (ap.primary)
        record.primary = ap.primary;
    if (HasMac(ap.bssid))
        memcpy(record.bssid, ap.bssid, 6);
    record.authmode = ap.authmode;
}

// Inferred fields belong to the caller's copy only. A newer scan may
// contain several APs with the same SSID/channel, invalidating an old guess.
void Radio::AddScanDetails(ConnectedAp& details) const {
    auto& record = details.record;
    if (details.used_password && record.authmode == WIFI_AUTH_OPEN)
        record.authmode = WIFI_AUTH_MAX;
    if ((HasMac(record.bssid) && record.authmode != WIFI_AUTH_MAX) || !snapshot ||
        esp_timer_get_time() - snapshot->observed_at_us > 300 * second)
        return;
    const Network* match = nullptr;
    for (size_t i = 0; i < snapshot->count; ++i) {
        const auto& row = snapshot->rows[i];
        if (strcmp(row.ssid, reinterpret_cast<char*>(record.ssid)))
            continue;
        if (HasMac(record.bssid) ? memcmp(record.bssid, row.bssid, 6)
                                 : (!record.primary || row.channel != record.primary))
            continue;
        if (match)
            return;
        match = &row;
    }
    if (!match)
        return;
    if (!HasMac(record.bssid)) {
        memcpy(record.bssid, match->bssid, 6);
        details.bssid_from_scan = true;
    }
    if (record.authmode == WIFI_AUTH_MAX && !(details.used_password && match->authmode == WIFI_AUTH_OPEN))
        record.authmode = match->authmode;
}

void Radio::CancelScan() {
    if (scanning) {
        esp_wifi_scan_stop();
        esp_wifi_clear_ap_list();
        Arm(0);
    }
    scanning = scan_needed = false;
    pending = 0;
}

void Radio::PollScan() {
    if (scan_needed && !scanning && !queued && (phase == Phase::Online || phase == Phase::Idle))
        StartScan();
}

void Radio::StartScan() {
    if (scanning)
        return;
    scanning = true;
    scan_needed = false;
    if (!pending) {
        if (!++sequence)
            ++sequence;
        pending = sequence;
    }
    wifi_scan_config_t scan{};
    scan.show_hidden = true;
    if (esp_wifi_scan_start(&scan, false) != ESP_OK) {
        FinishScan(false);
        return;
    }
    Arm(15 * second);
}

void Radio::FinishScan(bool success) {
    if (!scanning)
        return;
    Arm(0);
    scanning = scan_needed = false;
    uint16_t count = 0;
    success = success && esp_wifi_scan_get_ap_num(&count) == ESP_OK;
    count = std::min<uint16_t>(count, Scan::capacity);
    std::unique_ptr<wifi_ap_record_t[]> rows;
    if (success && count) {
        rows.reset(new (std::nothrow) wifi_ap_record_t[count]);
        success = rows && esp_wifi_scan_get_ap_records(&count, rows.get()) == ESP_OK;
    }
    if (!success || !count)
        esp_wifi_clear_ap_list();
    std::shared_ptr<Scan> result;
    if (success)
        result.reset(new (std::nothrow) Scan);
    if (result) {
        result->observed_at_us = esp_timer_get_time();
        hidden_seen = false;
        for (size_t i = 0; i < count; ++i) {
            const auto& ap = rows[i];
            if (!ap.ssid[0]) {
                hidden_seen = true;
                continue;
            }
            auto& item = result->rows[result->count++];
            memcpy(item.ssid, ap.ssid, 32);
            item.ssid[32] = 0;
            memcpy(item.bssid, ap.bssid, sizeof(item.bssid));
            item.channel = ap.primary;
            item.rssi = ap.rssi;
            item.authmode = ap.authmode;
        }
        snapshot = result;
        completed = pending;
    }
    pending = 0;
    if (link || queued)
        return;
    if (!result) {
        Retry();
        return;
    }
    next_candidate = 0;
    Next();
}

void Radio::Next() {
    // IDF scan results are RSSI ordered. Use only the strongest instance
    // of a saved SSID. The preferred network always gets first refusal.
    if (snapshot && profiles.Count()) {
        const auto& list = *snapshot;
        while (next_candidate <= list.count) {
            const size_t index = next_candidate++;
            const char* name = index ? list.rows[index - 1].ssid : profiles.Name(0);
            if (!strcmp(name, skip))
                continue;
            if (index && !strcmp(name, profiles.Name(0)))
                continue;
            size_t first = 0;
            while (first < list.count && strcmp(list.rows[first].ssid, name))
                ++first;
            // A hidden network never appears by name, so the preferred one
            // gets a directed join whenever an unnamed access point is near.
            const bool maybe_hidden = !index && first == list.count && hidden_seen;
            if (!maybe_hidden && (first == list.count || (index && first != index - 1)))
                continue;
            if (!profiles.Lookup(name, target))
                continue;
            attempts = 0;
            JoinTarget();
            return;
        }
    }
    Retry();
}
void Radio::Retry() {
    phase = Phase::Idle;
    skip[0] = 0;
    if (scan_needed) {
        StartScan();
        return;
    }
    Arm(profiles.Count() ? backoff * second : 0);
    backoff = std::min(300u, 2 * backoff);
}

void Radio::Expire() {
    if (!deadline || esp_timer_get_time() < deadline)
        return;
    deadline = 0;
    if (mode == Mode::Portal) {
        Switch(desired = Mode::Station);
        return;
    }
    if (mode != Mode::Station)
        return;
    if (scanning) {
        esp_wifi_scan_stop();
        FinishScan(false);
    } else if (phase == Phase::Starting) {
        Switch(Mode::Off);
        desired = Mode::Off;
    } else if (phase == Phase::Leaving) {
        wifi_ap_record_t ap_info{};
        if (esp_wifi_sta_get_ap_info(&ap_info) == ESP_ERR_WIFI_NOT_CONNECT) {
            AfterLeave();
        } else if (esp_timer_get_time() >= leave_limit) {
            if (target.ssid[0]) {
                failure = {Cause::SwitchFailed, ESP_ERR_TIMEOUT, {}};
                memcpy(failure.ssid, target.ssid, sizeof(failure.ssid));
            }
            target.Clear();
            resume_candidates = false;
            manual = false;
            if (link) {
                memcpy(target.ssid, connected.record.ssid, 32);
                phase = Phase::Online;
                PollScan();
            } else if (from_portal)
                Switch(desired = Mode::Portal);
            else
                Retry();
        } else {
            if (!disconnect_sent)
                disconnect_sent = esp_wifi_disconnect() == ESP_OK;
            Arm(2 * second);
        }
    } else if (phase == Phase::RetryAssociation) {
        if (target.ssid[0])
            JoinTarget();
        else
            Retry();
    } else if (phase == Phase::Associating)
        Failed(Cause::AssociationTimeout);
    else if (phase == Phase::Dhcp)
        Failed(Cause::DhcpTimeout);
    else if (phase == Phase::Idle)
        StartScan();
}

void Radio::Handle(esp_event_base_t base, int32_t id, void* data) {
    if (switching) {
        if (base == PXA_WIFI_COMMAND && (id == SetMode || id == Timeout)) {
            switching = false;
            Switch(desired, mode != Mode::Off);
        } else if (base == PXA_WIFI_COMMAND && id == Provision && data) {
            static_cast<Submission*>(data)->credentials.Clear();
        }
        return;
    }
    if (base == PXA_WIFI_COMMAND) {
        if (id == Timeout)
            Expire();
        if (id == Provision && data) {
            auto& form = *static_cast<Submission*>(data);
            if (mode == Mode::Portal && desired == mode && form.session == session) {
                queued = from_portal = true;
                saved = false;
                request = form.credentials;
                Switch(desired = Mode::Station);
            }
            form.credentials.Clear();
        }
        if (mode != Mode::Station || desired != mode)
            return;
        if (id == Join)
            Accept();
        if (id == Survey)
            PollScan();
        if (id == Advance && phase == Phase::Idle && !scanning && !queued)
            Next();
        if (id == Reevaluate) {
            if (phase == Phase::Online || phase == Phase::Associating || phase == Phase::Dhcp) {
                if (!target.ssid[0]) {
                    CancelScan();
                    Leave();
                }
            } else if (phase == Phase::Idle && !profiles.Count() && !scanning)
                Arm(0);
        }
        if (id == CheckLink && phase == Phase::Online) {
            wifi_ap_record_t ap_info{};
            if (esp_wifi_sta_get_ap_info(&ap_info) == ESP_ERR_WIFI_NOT_CONNECT)
                Lost(WIFI_REASON_NO_AP_FOUND);
        }
        return;
    }
    if (mode != Mode::Station || desired != mode)
        return;
    if (base == IP_EVENT) {
        const auto* ip = static_cast<const ip_event_got_ip_t*>(data);
        if (ip && ip->esp_netif == sta && ip->ip_info.ip.addr && target.ssid[0])
            GotIp();
        return;
    }
    switch (id) {
    case WIFI_EVENT_STA_START:
        if (phase == Phase::Starting)
            Start();
        break;
    case WIFI_EVENT_SCAN_DONE:
        FinishScan(data && static_cast<wifi_event_sta_scan_done_t*>(data)->status == 0);
        break;
    case WIFI_EVENT_STA_CONNECTED: {
        const auto* e = static_cast<const wifi_event_sta_connected_t*>(data);
        if (!e || phase != Phase::Associating || !Matches(e->ssid, e->ssid_len, target.ssid))
            break;
        connected = {};
        auto& ap_info = connected.record;
        memcpy(ap_info.ssid, e->ssid, e->ssid_len);
        memcpy(ap_info.bssid, e->bssid, sizeof(ap_info.bssid));
        ap_info.primary = e->channel;
        ap_info.authmode = e->authmode;
        ap_info.rssi = -127;
        phase = Phase::Dhcp;
        Arm(30 * second);
        break;
    }
    case WIFI_EVENT_STA_DISCONNECTED: {
        const auto* e = static_cast<const wifi_event_sta_disconnected_t*>(data);
        if (e && e->ssid_len && phase != Phase::Leaving && !Matches(e->ssid, e->ssid_len, target.ssid))
            break;
        Lost(e ? e->reason : 0);
        break;
    }
    default:
        break;
    }
}

bool Queue(const char* name, const char* secret, bool saved) {
    std::lock_guard<std::mutex> guard(radio.lock);
    if (!radio.ready || radio.desired != Mode::Station || radio.queued ||
        (!radio.switching && (radio.manual || radio.phase == Phase::Leaving)) ||
        !radio.request.Assign(name, secret))
        return false;
    if (!Post(Join)) {
        radio.request.Clear();
        return false;
    }
    radio.queued = true;
    radio.saved = saved;
    radio.failure = {};
    return true;
}
} // namespace

Manager& Manager::GetInstance() {
    static Manager instance;
    return instance;
}

bool Manager::Initialize(const Config& config) {
    std::lock_guard<std::mutex> guard(radio.lock);
    if (radio.ready)
        return true;
    // app_main owns NVS. Never format, re-initialize, or erase another
    // service's namespace, even when credential storage is unavailable.
    if (!radio.profiles.Load())
        ESP_LOGW("pxa_wifi", "Profiles unavailable; temporary joins only");
    radio.picker = config.station_for_picker;
    radio.persist = config.persist_networks;
    snprintf(radio.prefix, sizeof(radio.prefix), "%.26s", config.ssid_prefix);
    auto ok = [](esp_err_t e) { return e == ESP_OK || e == ESP_ERR_INVALID_STATE; };
    if (!ok(esp_netif_init()) || !ok(esp_event_loop_create_default()))
        return false;
    // Install IDF's default netif handlers before subscribing to STA events.
    radio.sta = esp_netif_create_default_wifi_sta();
    if (!radio.sta)
        return false;
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    cfg.nvs_enable = false;
    if (esp_wifi_init(&cfg) != ESP_OK) {
        esp_netif_destroy_default_wifi(radio.sta);
        radio.sta = nullptr;
        return false;
    }
    esp_timer_create_args_t args{};
    args.name = "pxa_wifi";
    args.arg = &radio;
    args.callback = [](void* ctx) {
        if (!Post(Timeout))
            esp_timer_start_once(static_cast<Radio*>(ctx)->timer, 50000);
    };
    auto listen = [](esp_event_base_t base, int id, esp_event_handler_instance_t* token) {
        return esp_event_handler_instance_register(base, id, Radio::Dispatch, &radio, token) == ESP_OK;
    };
    if (esp_timer_create(&args, &radio.timer) == ESP_OK &&
        listen(PXA_WIFI_COMMAND, ESP_EVENT_ANY_ID, &radio.commands) &&
        listen(WIFI_EVENT, ESP_EVENT_ANY_ID, &radio.wifi_events) &&
        listen(IP_EVENT, IP_EVENT_STA_GOT_IP, &radio.ip_events)) {
        radio.ready = true;
        return true;
    }
    if (radio.wifi_events)
        esp_event_handler_instance_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, radio.wifi_events);
    if (radio.commands)
        esp_event_handler_instance_unregister(PXA_WIFI_COMMAND, ESP_EVENT_ANY_ID, radio.commands);
    if (radio.timer)
        esp_timer_delete(radio.timer);
    radio.timer = nullptr;
    radio.commands = radio.wifi_events = nullptr;
    esp_wifi_deinit();
    esp_netif_destroy_default_wifi(radio.sta);
    radio.sta = nullptr;
    return false;
}

void Manager::SetEventCallback(std::function<void(Event)> callback) {
    std::lock_guard<std::mutex> guard(radio.lock);
    radio.callback = std::move(callback);
}
void Manager::StartStation() {
    std::lock_guard<std::mutex> guard(radio.lock);
    radio.Select(Mode::Station);
}
void Manager::StopStation() {
    std::lock_guard<std::mutex> guard(radio.lock);
    if (radio.desired == Mode::Station)
        radio.Select(Mode::Off);
}
void Manager::StartConfigAp() {
    std::lock_guard<std::mutex> guard(radio.lock);
    radio.Select(Mode::Portal);
}
void Manager::StopConfigAp() {
    std::lock_guard<std::mutex> guard(radio.lock);
    if (radio.desired == Mode::Portal)
        radio.Select(Mode::Off);
}
bool Manager::IsConnected() const {
    std::lock_guard<std::mutex> guard(radio.lock);
    return radio.link && radio.desired == Mode::Station;
}
int Manager::GetRssi() const {
    std::lock_guard<std::mutex> guard(radio.lock);
    if (!radio.link || radio.desired != Mode::Station)
        return -127;
    radio.Sample();
    return radio.connected.record.rssi;
}
bool Manager::GetConnectedAccessPoint(ConnectedAp* out) const {
    std::lock_guard<std::mutex> guard(radio.lock);
    if (!out || !radio.link || radio.desired != Mode::Station)
        return false;
    radio.Sample();
    *out = radio.connected;
    radio.AddScanDetails(*out);
    return true;
}
bool Manager::ReadJoinTarget(char* name, size_t capacity, JoinFailure* failure) const {
    std::lock_guard<std::mutex> guard(radio.lock);
    if (!name || !capacity || !failure || radio.desired != Mode::Station)
        return false;
    const char* value = radio.queued                                  ? radio.request.ssid
                        : radio.link && radio.phase != Phase::Leaving ? ""
                                                                      : radio.target.ssid;
    snprintf(name, capacity, "%s", value);
    *failure = radio.failure;
    return true;
}
bool Manager::Connect(const char* ssid, const char* password) {
    return Queue(ssid, password, false);
}
bool Manager::ConnectSaved(const char* ssid) {
    return Queue(ssid, "", true);
}

size_t Manager::SavedNames(Name* out, size_t capacity) const {
    static_assert(max_saved == Profiles::capacity);
    std::lock_guard<std::mutex> guard(radio.lock);
    if (!out)
        return radio.profiles.Count();
    const auto n = std::min(capacity, radio.profiles.Count());
    for (size_t i = 0; i < n; ++i)
        memcpy(out[i], radio.profiles.Name(i), sizeof(Name));
    return n;
}
bool Manager::Forget(const char* ssid) {
    std::lock_guard<std::mutex> guard(radio.lock);
    if (!radio.ready || !radio.persist || !ssid || !*ssid || !Post(Reevaluate) ||
        !radio.profiles.Forget(ssid))
        return false;
    if (radio.queued && !strcmp(ssid, radio.request.ssid)) {
        radio.queued = false;
        radio.request.Clear();
    }
    if (!strcmp(ssid, radio.target.ssid)) {
        radio.target.Clear();
        radio.manual = false;
    }
    return true;
}

uint32_t Manager::RequestScan(bool refresh, bool picker) {
    std::lock_guard<std::mutex> guard(radio.lock);
    if (radio.desired == Mode::Portal && picker && radio.picker)
        radio.Select(Mode::Station);
    if (radio.desired != Mode::Station)
        return 0;
    if (radio.pending)
        return radio.pending;
    if (!refresh && radio.completed && radio.snapshot &&
        esp_timer_get_time() - radio.snapshot->observed_at_us < cache_lifetime)
        return radio.completed;
    if (!Post(Survey))
        return 0;
    if (!++radio.sequence)
        ++radio.sequence;
    radio.scan_needed = true;
    return radio.pending = radio.sequence;
}
ScanStatus Manager::ReadScan(uint32_t ticket, Snapshot& result) const {
    std::lock_guard<std::mutex> guard(radio.lock);
    if (!ticket || radio.desired != Mode::Station)
        return ScanStatus::Failed;
    if (radio.pending == ticket)
        return ScanStatus::Waiting;
    if (!radio.snapshot || !radio.completed || int32_t(radio.completed - ticket) < 0)
        return ScanStatus::Failed;
    result = radio.snapshot;
    return ScanStatus::Ready;
}
} // namespace pxa_wifi

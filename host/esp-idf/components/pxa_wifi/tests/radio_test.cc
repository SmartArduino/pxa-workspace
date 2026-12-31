// SPDX-License-Identifier: Apache-2.0
#include "fake_idf.h"
#include "pxa_wifi/manager.h"
#include "portal.h"
#include "form.h"
#include <pxa_ext/wifi_location.h>
#include <cstdio>

extern "C" pxa_status_t pxa_esp_wifi_location_read(void*, pxa_wl_snapshot_t*);
using namespace pxa_wifi;
static uint32_t portal_id;
static PortalSubmit submit;
bool pxa_wifi::StartPortal(uint32_t id, PortalSubmit callback) {
    assert(mode == WIFI_MODE_AP);
    portal_id = id;
    submit = callback;
    return true;
}
void pxa_wifi::StopPortal() {
    portal_id = 0;
}

static Manager& wifi = Manager::GetInstance();
static std::string selected() {
    const char* s = reinterpret_cast<char*>(configured.sta.ssid);
    return std::string(s, strnlen(s, 32));
}
static void associate() {
    wifi_event_sta_connected_t e{};
    e.ssid_len = selected().size();
    memcpy(e.ssid, configured.sta.ssid, e.ssid_len);
    e.channel = 6;
    linked = true;
    current = {};
    current.rssi = -60;
    memcpy(current.ssid, e.ssid, e.ssid_len);
    emit(WIFI_EVENT, WIFI_EVENT_STA_CONNECTED, &e);
}
static void ip() {
    ip_event_got_ip_t e{&sta, {{123}}};
    emit(IP_EVENT, IP_EVENT_STA_GOT_IP, &e);
}
static void lost(const char* name = "", int reason = 202) {
    linked = false;
    wifi_event_sta_disconnected_t e{};
    e.reason = reason;
    e.ssid_len = strlen(name);
    memcpy(e.ssid, name, e.ssid_len);
    emit(WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, &e);
    drain();
}
static void done(int status = 0) {
    wifi_event_sta_scan_done_t e{status};
    emit(WIFI_EVENT, WIFI_EVENT_SCAN_DONE, &e);
    drain();
}
static wifi_ap_record_t network(const char* name, int8_t strength, uint8_t id) {
    wifi_ap_record_t row{};
    memcpy(row.ssid, name, strlen(name));
    row.bssid[5] = id;
    row.primary = 6;
    row.rssi = strength;
    row.authmode = 3;
    return row;
}
static void profiles_test() {
    Profiles saved;
    Credentials key;
    legacy("ssid", "old");
    legacy("password", "original");
    legacy("ssid9", "other");
    legacy("password9", "second");
    assert(saved.Load() && saved.Count() == 2 && writes == 0);
    assert(saved.Lookup("old", key) && !strcmp(key.password, "original"));
    assert(saved.Prefer(key) && writes == 0);
    assert(saved.Lookup("other", key) && saved.Prefer(key));
    assert(!strcmp(saved.Name(0), "other") && writes == 1);
    assert(!storage.count("password9") && storage.count("password"));
    assert(saved.Load() && saved.Lookup("other", key));
    assert(saved.Forget("other") && saved.Load() && !saved.Lookup("other", key));
    assert(!key.Assign("", "invalid") && !key.Assign(std::string(33, 'x').c_str(), ""));
    assert(!key.Assign("a", std::string(65, 'y').c_str()));
    assert(key.Assign(std::string(32, 'a').c_str(), std::string(64, 'b').c_str()));
    assert(saved.Prefer(key) && saved.Load() && saved.Count() == 2);
    for (int i = 0; i < 3; ++i) {
        const auto copy = storage;
        fail_open = i == 0;
        fail_set = i == 1;
        fail_commit = i == 2;
        assert(!saved.Forget("old") && saved.Count() == 2 && storage == copy);
        fail_open = fail_set = fail_commit = false;
    }
    for (int i = 0; i < 12; ++i) {
        assert(key.Assign(("new" + std::to_string(i)).c_str(), "") && saved.Prefer(key));
    }
    assert(saved.Load() && saved.Count() == 10 && !strcmp(saved.Name(0), "new11"));
    assert(!saved.Lookup("new1", key) && saved.Lookup("new2", key));
    storage["pxa_v1_0"] = {1, 2, 3};
    assert(!saved.Load() && !saved.Prefer(key));
    storage.clear();
    writes = commits = 0;
}
static void form_test() {
    Credentials c;
    auto parse = [&](std::string body) { return ParseForm(body.data(), body.size(), "abc", c); };
    assert(parse("token=abc&ssid=a%26b+c&password=p%25%2B%3D"));
    assert(!strcmp(c.ssid, "a&b c") && !strcmp(c.password, "p%+="));
    assert(parse("token=abc&ssid=open&password="));
    assert(!parse("token=bad&ssid=a&password=p"));
    assert(!parse("token=abc&ssid=x%00&password=x"));
    assert(!parse("token=abc&ssid=a&password=x%"));
    assert(!parse("token=abc&ssid=x&password=a&ssid=y"));
    assert(!parse("token=abc&ssid=x&password=" + std::string(65, 'a')));
}
static void rescue_test() {
    legacy("ssid", "main");
    legacy("password", "original");
    auto before = storage;
    assert(wifi.Initialize({"PXA-Rescue", false, false}));
    wifi.StartStation();
    drain();
    emit(WIFI_EVENT, WIFI_EVENT_STA_START);
    assert(selected() == "main" && !scans);
    associate();
    ip();
    assert(!wifi.Forget("main"));
    assert(wifi.Connect("temporary", "temporary-password"));
    drain();
    lost();
    associate();
    ip();
    assert(wifi.IsConnected() && storage == before && !writes && !commits);
    wifi.StartConfigAp();
    drain();
    assert(portal_id && !wifi.RequestScan(true, true));
    Credentials c;
    assert(c.Assign("portal", "from-form"));
    assert(submit(portal_id, c));
    drain();
    emit(WIFI_EVENT, WIFI_EVENT_STA_START);
    associate();
    ip();
    assert(wifi.IsConnected() && storage == before && !writes && !commits);
    puts("PXA Wi-Fi: read-only Rescue joins passed");
}
int main(int argc, char**) {
    if (argc > 1) {
        rescue_test();
        return 0;
    }
    profiles_test();
    form_test();
    int up = 0, down = 0;
    wifi.SetEventCallback([&](Event event) {
        if (event == Event::Connected) {
            assert(wifi.IsConnected());
            ++up;
        }
        if (event == Event::Disconnected) {
            assert(!wifi.IsConnected());
            ++down;
        }
    });
    assert(wifi.Initialize({"PXA", true}));
    wifi.StartStation();
    drain();
    emit(WIFI_EVENT, WIFI_EVENT_STA_START);
    assert(!scans && !delay);
    full = true;
    assert(!wifi.Connect("a", "password"));
    full = false;
    assert(wifi.Connect("first", "password"));
    assert(!wifi.Connect("second", "password") && !writes && !joins);
    drain();
    assert(joins == 1 && !leaves && selected() == "first");
    ip();
    assert(!wifi.IsConnected());
    associate();
    assert(!writes && !wifi.IsConnected());
    ip();
    assert(wifi.IsConnected() && writes == 1 && up == 1);
    assert(wifi.ConnectSaved("first"));
    drain();
    assert(writes == 1 && joins == 1);
    for (int i = 0; i < 500; ++i)
        assert(wifi.GetRssi() == -60);
    assert(samples == 1);
    now += 5000000;
    query_error = ESP_FAIL;
    assert(wifi.GetRssi() == -60 && samples == 2);
    query_error = ESP_OK;
    Snapshot snapshot;
    const auto request = wifi.RequestScan(true, true);
    assert(request && wifi.RequestScan(true, false) == request);
    drain();
    assert(scans == 1 && wifi.ReadScan(request, snapshot) == ScanStatus::Waiting);
    visible = {network("first", -45, 1), network("first", -70, 2), network("other", -75, 3)};
    visible[0].primary = 11;
    done();
    assert(reads == 1 && wifi.ReadScan(request, snapshot) == ScanStatus::Ready);
    assert(snapshot->count == 3 && snapshot->rows[0].rssi == -45);
    ConnectedAp details;
    assert(wifi.GetConnectedAccessPoint(&details) && details.used_password &&
           details.record.authmode != WIFI_AUTH_OPEN && details.bssid_from_scan &&
           details.record.bssid[5] == 2);
    assert(wifi.RequestScan(false, true) == request && scans == 1);
    auto retained = snapshot;
    auto refresh = wifi.RequestScan(true, true);
    drain();
    visible.assign(49, network("first", -51, 4));
    done();
    assert(wifi.ReadScan(refresh, snapshot) == ScanStatus::Ready && snapshot->count == 32);
    assert(wifi.GetConnectedAccessPoint(&details) && !details.bssid_from_scan && !details.record.bssid[5]);
    current.bssid[5] = 9;
    now += 5000000;
    assert(wifi.GetConnectedAccessPoint(&details) && !details.bssid_from_scan &&
           details.record.bssid[5] == 9);
    assert(retained->count == 3 && retained->rows[0].bssid[5] == 1);
    auto timeout = wifi.RequestScan(true, true);
    drain();
    expire();
    assert(wifi.ReadScan(timeout, snapshot) == ScanStatus::Failed && wifi.IsConnected());
    assert(wifi.Connect("second", "new-password"));
    drain();
    assert(leaves == 1 && selected() == "first" && wifi.IsConnected());
    expire();
    assert(selected() == "first"); // asynchronous leave is still pending
    lost("first");
    assert(selected() == "second" && down == 1);
    ip();
    assert(!wifi.IsConnected());
    lost("first"); // delayed notification for a different SSID
    associate();
    ip();
    Manager::Name names[10];
    assert(writes == 2 && wifi.SavedNames(names, 10) == 2 && !strcmp(names[0], "second"));
    // Switching saved networks: reason 2 can arrive after the old AP
    // disconnects. No stale event may spend the retry or reselect that AP.
    auto scan_id = wifi.RequestScan(true, true);
    drain();
    visible = {network("first", -45, 1), network("second", -51, 2)};
    visible[0].primary = 11;
    done();
    assert(wifi.ReadScan(scan_id, snapshot) == ScanStatus::Ready);
    assert(wifi.ConnectSaved("first"));
    drain();
    lost("second");
    assert(selected() == "first" && configured.sta.channel == 11);
    assert(configured.sta.scan_method == WIFI_ALL_CHANNEL_SCAN && configured.sta.failure_retry_cnt == 1);
    assert(configured.sta.sort_method == WIFI_CONNECT_AP_BY_SIGNAL);
    const auto before_retry = joins;
    const auto original = configured;
    lost("first", WIFI_REASON_AUTH_EXPIRE);
    lost("second");
    lost("first", WIFI_REASON_AUTH_EXPIRE);
    assert(joins == before_retry && delay == 350000);
    expire();
    assert(joins == before_retry + 1 && selected() == "first");
    assert(configured.sta.channel == 0 && configured.sta.scan_method == WIFI_ALL_CHANNEL_SCAN);
    assert(!memcmp(configured.sta.password, original.sta.password, sizeof(configured.sta.password)));
    associate();
    ip();
    assert(wifi.IsConnected() && writes == 3);
    assert(wifi.ConnectSaved("second"));
    drain();
    lost("first");
    const auto before_handshake = joins;
    lost("second", WIFI_REASON_HANDSHAKE_TIMEOUT);
    assert(joins == before_handshake && delay == 350000);
    expire();
    assert(joins == before_handshake + 1 && selected() == "second");
    associate();
    ip();
    assert(wifi.IsConnected() && writes == 4);
    assert(wifi.Connect("bad", "bad-password"));
    drain();
    linked = false;
    expire(); // driver dropped the leave event
    assert(selected() == "bad");
    lost();
    lost();
    char target[33];
    JoinFailure failure;
    assert(wifi.ReadJoinTarget(target, sizeof(target), &failure));
    assert(failure.cause == JoinFailure::Cause::Disconnected && !strcmp(failure.ssid, "bad"));
    assert(writes == 4);
    visible = {network("first", -45, 1), network("second", -70, 2)};
    done();
    assert(selected() == "second");
    lost();
    lost();
    assert(selected() == "first");
    associate();
    ip();
    assert(wifi.ReadJoinTarget(target, sizeof(target), &failure) && !strcmp(failure.ssid, "bad"));
    assert(writes == 4 && wifi.IsConnected());
    wifi.StopStation();
    drain();
    wifi.StartStation();
    drain();
    const auto before = scans;
    emit(WIFI_EVENT, WIFI_EVENT_STA_START);
    assert(selected() == "second" && scans == before);
    assert(configured.sta.failure_retry_cnt == 0 && configured.sta.scan_method != WIFI_ALL_CHANNEL_SCAN);
    auto deferred = wifi.RequestScan(true, true);
    drain();
    assert(scans == before);
    associate();
    ip();
    assert(scans == before + 1);
    done();
    assert(wifi.ReadScan(deferred, snapshot) == ScanStatus::Ready);
    assert(wifi.Connect("timeout", "new-password"));
    drain();
    lost();
    associate();
    expire();
    assert(wifi.ReadJoinTarget(target, sizeof(target), &failure) &&
           failure.cause == JoinFailure::Cause::DhcpTimeout && writes == 4);
    lost();
    done();
    associate();
    ip();
    assert(wifi.Forget("second"));
    drain();
    lost();
    done();
    assert(selected() == "first" && wifi.SavedNames(names, 10) == 1);
    associate();
    ip();
    assert(wifi.ConnectSaved("second"));
    drain();
    assert(wifi.ReadJoinTarget(target, sizeof(target), &failure) &&
           failure.cause == JoinFailure::Cause::CredentialsMissing && wifi.IsConnected());
    stop_error = ESP_FAIL;
    wifi.StartConfigAp();
    drain();
    assert(!portal_id && mode == WIFI_MODE_STA && running);
    stop_error = ESP_OK;
    expire();
    assert(portal_id && !wifi.IsConnected() && !wifi.RequestScan(true, false));
    const auto old_session = portal_id;
    Credentials c;
    assert(c.Assign("portal", "from-form"));
    assert(submit(portal_id, c));
    drain();
    assert(!portal_id && mode == WIFI_MODE_STA);
    emit(WIFI_EVENT, WIFI_EVENT_STA_START);
    assert(selected() == "portal");
    lost();
    lost();
    assert(portal_id && portal_id != old_session);
    assert(submit(old_session, c));
    drain();
    assert(portal_id);
    assert(submit(portal_id, c));
    drain();
    emit(WIFI_EVENT, WIFI_EVENT_STA_START);
    associate();
    ip();
    assert(wifi.SavedNames(names, 10) == 2 && !strcmp(names[0], "portal"));
    wifi.StartConfigAp();
    drain();
    auto picker = wifi.RequestScan(false, true);
    drain();
    assert(!portal_id && picker && mode == WIFI_MODE_STA);
    emit(WIFI_EVENT, WIFI_EVENT_STA_START);
    associate();
    ip();
    done();
    assert(wifi.ReadScan(picker, snapshot) == ScanStatus::Ready);
    pxa_wl_snapshot_t location{};
    int start_scans = scans;
    auto combined = wifi.RequestScan(true, true);
    assert(pxa_esp_wifi_location_read(nullptr, &location) == PXA_STATUS_WOULD_BLOCK);
    drain();
    assert(scans == start_scans + 1);
    visible = {network("private_nomap", -25, 1), network("local", -30, 2), network("multicast", -35, 3),
               network("first", -45, 4), network("first", -50, 5), network("missing", -55, 0)};
    visible[1].bssid[0] = 2;
    visible[2].bssid[0] = 1;
    done();
    assert(wifi.ReadScan(combined, snapshot) == ScanStatus::Ready && snapshot->count == 6);
    assert(pxa_esp_wifi_location_read(nullptr, &location) == PXA_STATUS_OK);
    assert(location.count == 2 && location.aps[0].bssid[5] == 4 && location.aps[1].bssid[5] == 5);
    now += 11000000; // Location's cache expired, but the radio result is still fresh.
    assert(pxa_esp_wifi_location_read(nullptr, &location) == PXA_STATUS_OK && scans == start_scans + 1);

    // Coalescing a stop and restart must not replay an obsolete join/scan.
    assert(wifi.Connect("obsolete", "not-saved"));
    auto abandoned = wifi.RequestScan(true, true);
    wifi.StopStation();
    wifi.StartStation();
    auto renewed = wifi.RequestScan(true, true);
    drain();
    emit(WIFI_EVENT, WIFI_EVENT_STA_START);
    assert(selected() == "portal" && abandoned != renewed);
    assert(wifi.ReadScan(abandoned, snapshot) == ScanStatus::Failed);
    associate();
    ip();
    done();
    assert(wifi.ReadScan(renewed, snapshot) == ScanStatus::Ready);
    assert(wifi.Connect("timed-out", "pw"));
    drain();
    lost();
    expire();
    assert(wifi.ReadJoinTarget(target, sizeof(target), &failure) &&
           failure.cause == JoinFailure::Cause::AssociationTimeout);
    lost();
    visible.assign(31, network("unknown", -45, 1));
    visible.push_back(network("first", -65, 3));
    start_scans = scans;
    done();
    assert(selected() == "first");
    lost();
    lost();
    assert(scans == start_scans && delay == 5000000);
    expire();
    assert(scans == start_scans + 1);
    done();
    expire();
    lost();
    assert(scans == start_scans + 1 && delay == 10000000);
    // A hidden preferred network is back in range: no scan row has its name.
    visible = {network("unknown", -45, 1), network("", -50, 2), network("first", -65, 3)};
    expire();
    done();
    assert(selected() == "portal");
    lost();
    lost();
    assert(selected() == "first"); // Not that one after all: use a visible network.
    lost();
    lost();
    // Without an unnamed access point nearby, it is not worth an attempt.
    visible.erase(visible.begin() + 1);
    expire();
    done();
    assert(selected() == "first");
    lost();
    full = true;
    wifi.StopStation();
    full = false;
    expire();
    assert(!running);
    wifi.StopStation();
    drain();
    assert(!wifi.RequestScan(true, true) && !wifi.IsConnected() && !delay);
    puts("PXA Wi-Fi: credentials, form, radio, shared scans, failover, portal and RSSI passed");
}

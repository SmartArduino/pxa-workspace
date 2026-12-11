#!/usr/bin/env python3
"""Run the production station against a deterministic ESP event queue."""
import os
from pathlib import Path
import subprocess
import tempfile

STUB = r'''
#pragma once
#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <string>
#include <vector>
using esp_err_t=int;
constexpr int ESP_OK=0, ESP_FAIL=-1, ESP_ERR_WIFI_STATE=2, ESP_ERR_WIFI_NOT_CONNECT=3, ESP_ERR_TIMEOUT=4;
#define ESP_LOGI(...) ((void)0)
#define ESP_LOGW(...) ((void)0)
#define ESP_ERROR_CHECK(value) assert((value)==ESP_OK)
#define BIT0 1
#define BIT1 2
#define BIT2 4
#define pdTRUE 1
#define pdFALSE 0
#define pdMS_TO_TICKS(ms) (ms)
#define portTICK_PERIOD_MS 1
using EventBits_t=uint32_t;
using EventGroupHandle_t=uint32_t*;
inline auto xEventGroupCreate(){return new uint32_t(0);}
inline void vEventGroupDelete(EventGroupHandle_t g){delete g;}
inline auto xEventGroupGetBits(EventGroupHandle_t g){return *g;}
inline auto xEventGroupClearBits(EventGroupHandle_t g,uint32_t b){*g&=~b;return *g;}
inline auto xEventGroupSetBits(EventGroupHandle_t g,uint32_t b){*g|=b;return *g;}
inline std::function<void()> wait_hook;
inline auto xEventGroupWaitBits(EventGroupHandle_t g,uint32_t bits,int clear,int,int){
 if(!(*g&bits) && wait_hook)wait_hook();
 const auto result=*g;if(clear)*g&=~bits;return result;
}
using esp_event_base_t=const char*;
using esp_event_handler_instance_t=void*;
using Handler=void(*)(void*,esp_event_base_t,int32_t,void*);
inline const char* WIFI_EVENT="wifi";
inline const char* IP_EVENT="ip";
constexpr int ESP_EVENT_ANY_ID=-1, WIFI_EVENT_STA_START=1, WIFI_EVENT_SCAN_DONE=2;
constexpr int WIFI_EVENT_STA_DISCONNECTED=3, WIFI_EVENT_STA_CONNECTED=4, IP_EVENT_STA_GOT_IP=5;
constexpr int WIFI_REASON_ASSOC_LEAVE=8, WIFI_REASON_NO_AP_FOUND=201, WIFI_REASON_AUTH_FAIL=202, WIFI_REASON_CONNECTION_FAIL=205;
#define ESP_EVENT_DEFINE_BASE(name) const char* name=#name
struct Registration{esp_event_base_t base;int id;Handler fn;void* owner;};
inline std::vector<Registration*> registrations;
struct Event{esp_event_base_t base;int id;std::vector<unsigned char> data;};
inline std::vector<Event> events;
inline bool fail_post=false;
inline int esp_event_handler_instance_register(esp_event_base_t b,int id,Handler fn,void* owner,void** result){
 auto* r=new Registration{b,id,fn,owner};registrations.push_back(r);*result=r;return ESP_OK;
}
inline int esp_event_handler_instance_unregister(esp_event_base_t,int,void* token){
 auto* r=static_cast<Registration*>(token);registrations.erase(std::find(registrations.begin(),registrations.end(),r));delete r;return ESP_OK;
}
inline int esp_event_post(esp_event_base_t b,int id,const void* data,size_t n,int){
 if(fail_post)return ESP_FAIL;
 const auto* bytes=static_cast<const unsigned char*>(data);
 events.push_back({b,id,{bytes,bytes+n}});return ESP_OK;
}
inline void deliver(esp_event_base_t b,int id,void* data){
 for(auto* r:registrations)if(r->base==b && (r->id==id || r->id==ESP_EVENT_ANY_ID))r->fn(r->owner,b,id,data);
}
inline void pump(){
 while(!events.empty()){auto e=events.front();events.erase(events.begin());deliver(e.base,e.id,e.data.data());}
}
struct esp_timer_create_args_t {void(*callback)(void*);void* arg;int dispatch_method;const char* name;bool skip_unhandled_events;};
using esp_timer_handle_t=int*;
constexpr int ESP_TIMER_TASK=0;
inline int64_t fake_now=1000000, timer_delay=0;
inline esp_timer_create_args_t retry_timer{};
inline int64_t esp_timer_get_time(){return fake_now;}
inline int esp_timer_create(const esp_timer_create_args_t* args,esp_timer_handle_t* h){
 retry_timer=*args;*h=new int(0);return ESP_OK;
}
inline int esp_timer_stop(esp_timer_handle_t){timer_delay=0;return ESP_OK;}
inline int esp_timer_delete(esp_timer_handle_t h){delete h;retry_timer={};return ESP_OK;}
inline int scan_rearms=0;
inline int esp_timer_start_once(esp_timer_handle_t,int64_t delay){
 timer_delay=delay;if(delay!=2000000&&delay!=30000000)++scan_rearms;return ESP_OK;
}
inline void expire_timer(){
 assert(timer_delay&&retry_timer.callback);fake_now+=timer_delay;timer_delay=0;
 retry_timer.callback(retry_timer.arg);pump();
}
using nvs_handle_t=int;
constexpr int NVS_READONLY=0,NVS_READWRITE=1;
inline std::map<std::string,std::string> nvs_strings;
inline int saves=0;
inline int nvs_open(const char*,int,int* h){*h=1;return ESP_OK;}
inline int nvs_set_str(int,const char* key,const char* value){nvs_strings[key]=value;return ESP_OK;}
inline int nvs_erase_key(int,const char* key){nvs_strings.erase(key);return ESP_OK;}
inline int nvs_commit(int){++saves;return ESP_OK;}
inline int nvs_get_str(int,const char* key,char* value,size_t* length){
 const auto i=nvs_strings.find(key);if(i==nvs_strings.end()||*length<i->second.size()+1)return ESP_FAIL;
 *length=i->second.size()+1;std::memcpy(value,i->second.c_str(),*length);return ESP_OK;
}
inline int nvs_get_i8(int,const char*,int8_t*){return ESP_FAIL;}
inline int nvs_get_u8(int,const char*,uint8_t*){return ESP_FAIL;}
inline void nvs_close(int){}
inline const char* esp_err_to_name(int){return "fake-error";}
using wifi_auth_mode_t=int;
constexpr int WIFI_IF_STA=0, WIFI_MODE_STA=0, WIFI_AUTH_OPEN=0, WIFI_AUTH_MAX=18;
struct wifi_ap_record_t {uint8_t ssid[33]{};int8_t rssi=-40;int authmode=1;uint8_t bssid[6]{};uint8_t primary=1;};
struct wifi_config_t {struct {uint8_t ssid[32],password[64];int listen_interval,channel;uint8_t bssid[6];bool bssid_set;}sta;};
struct wifi_event_sta_scan_done_t {unsigned status;};
struct wifi_event_sta_disconnected_t {int reason; uint8_t ssid[32]{}, ssid_len=0;};
struct wifi_event_sta_connected_t {uint8_t ssid[32];uint8_t ssid_len;uint8_t bssid[6],channel;int authmode;};
using wifi_ps_type_t=int;
constexpr int WIFI_PS_MAX_MODEM=0,WIFI_PS_MIN_MODEM=1,WIFI_PS_NONE=2;
inline int radio_connects=0,radio_disconnects=0,radio_scans=0,radio_configs=0;
inline int configure_result=ESP_OK, scan_start_result=ESP_OK;
inline bool linked=false, drop_leave_event=false, defer_disconnect=false;
inline int disconnect_result=ESP_OK, ap_query_result=ESP_OK;
inline wifi_config_t last_config{};
inline int esp_wifi_set_config(int,const wifi_config_t* c){
 ++radio_configs;if(linked)return ESP_ERR_WIFI_STATE;last_config=*c;return configure_result;
}
inline int esp_wifi_disconnect(){
 ++radio_disconnects;
 if(disconnect_result!=ESP_OK||defer_disconnect)return disconnect_result;
 linked=false;if(drop_leave_event)return ESP_OK;
 wifi_event_sta_disconnected_t e{8};return esp_event_post(WIFI_EVENT,WIFI_EVENT_STA_DISCONNECTED,&e,sizeof(e),0);
}
inline int connect_result=ESP_OK;
inline int esp_wifi_connect(){++radio_connects;return connect_result;}
inline int esp_wifi_scan_start(void*,bool){++radio_scans;return scan_start_result;}
inline int esp_wifi_scan_stop(){return ESP_OK;}
inline int esp_wifi_stop(){return ESP_OK;}
inline int esp_wifi_start(){return ESP_OK;}
inline int esp_wifi_set_mode(int){return ESP_OK;}
inline int esp_wifi_set_max_tx_power(int){return ESP_OK;}
inline int esp_wifi_set_ps(int){return ESP_OK;}
inline std::string visible_ssid="example-net", weaker_ssid;
inline int scan_record_reads=0;
inline uint8_t primary_channel=1, secondary_channel=1;
inline int esp_wifi_scan_get_ap_num(uint16_t* n){*n=visible_ssid.empty()?0:(weaker_ssid.empty()?1:2);return ESP_OK;}
inline int esp_wifi_scan_get_ap_records(uint16_t* n,wifi_ap_record_t* a){
 ++scan_record_reads;*a={};a->bssid[5]=1;a->primary=primary_channel;std::strcpy(reinterpret_cast<char*>(a->ssid),visible_ssid.c_str());
 if(*n>1){a[1]={};a[1].bssid[5]=2;a[1].primary=secondary_channel;a[1].rssi=-70;std::strcpy(reinterpret_cast<char*>(a[1].ssid),weaker_ssid.c_str());}
 return ESP_OK;
}
inline wifi_ap_record_t active_ap{};
inline int esp_wifi_sta_get_ap_info(wifi_ap_record_t* a){
 if(ap_query_result!=ESP_OK)return ap_query_result;
 *a=active_ap;return linked?ESP_OK:ESP_ERR_WIFI_NOT_CONNECT;
}
using esp_netif_t=int;
inline auto esp_netif_create_default_wifi_sta(){return new int(0);}
inline void esp_netif_destroy_default_wifi(esp_netif_t* n){delete n;}
struct ip_event_got_ip_t{struct {uint32_t ip;}ip_info;};
inline void join_current() {
 wifi_event_sta_connected_t association{};
 while(association.ssid_len<sizeof(association.ssid)&&last_config.sta.ssid[association.ssid_len]) ++association.ssid_len;
 std::memcpy(association.ssid,last_config.sta.ssid,association.ssid_len);
 std::memset(active_ap.ssid,0,sizeof(active_ap.ssid));
 std::memcpy(active_ap.ssid,association.ssid,association.ssid_len);
 deliver(WIFI_EVENT,WIFI_EVENT_STA_CONNECTED,&association);
 linked=true;
 ip_event_got_ip_t ip{};deliver(IP_EVENT,IP_EVENT_STA_GOT_IP,&ip);
}
inline void lose_link(wifi_event_sta_disconnected_t& reason) {
 linked=false;
 deliver(WIFI_EVENT,WIFI_EVENT_STA_DISCONNECTED,&reason);
}
inline const char* esp_ip4addr_ntoa(const uint32_t*,char* out,size_t n){std::snprintf(out,n,"192.0.2.1");return out;}
'''

TEST = r'''
#include "wifi_station.h"
#include "ssid_manager.h"
#include <thread>
int main(){
 {
 WifiStation station;station.Start();
 std::string name="example-net",password="test-password";
 assert(station.Connect(name,password));
 char target[33]{};
 station.ReadJoinTarget(target,sizeof(target));assert(std::string(target)==name);
 assert(radio_connects==0 && radio_configs==0 && saves==0); // UI never calls driver/NVS.
 name="changed";password="changed";
 assert(!station.Connect(name,password)); // One pending request, no duplicate submission.
 std::vector<WifiNetwork> networks;
 assert(station.ScanNetworks(&networks,true) && radio_scans==0); // Join cannot be interrupted by scanning.
 deliver(WIFI_EVENT,WIFI_EVENT_SCAN_DONE,nullptr);
 assert(radio_connects==0); // A stale background scan cannot override explicit selection.
 pump();
 assert(radio_connects==1 && radio_configs==1 && radio_disconnects==0 && saves==0);
 station.ReadJoinTarget(target,sizeof(target));assert(std::string(target)=="example-net");
 assert(std::string(reinterpret_cast<char*>(last_config.sta.ssid))=="example-net");
 assert(std::string(reinterpret_cast<char*>(last_config.sta.password))=="test-password");
 // The first join did not unnecessarily disconnect the idle driver.
 join_current();
 assert(station.IsConnected());
 station.ReadJoinTarget(target,sizeof(target));assert(!*target);
 deliver(WIFI_EVENT,WIFI_EVENT_SCAN_DONE,nullptr);
 assert(radio_connects==1); // A healthy connection survives background scan completion.
 assert(station.Connect("example-net","test-password"));pump();
 assert(radio_connects==1 && saves==1); // Selecting the same connected network is harmless.
 wifi_event_sta_disconnected_t dropped{203};lose_link(dropped);
 assert(radio_connects==2); // A real disconnect still retries.
 fail_post=true;assert(!station.Connect("second-net","test-password"));fail_post=false;
 assert(station.Connect("second-net","test-password"));
 station.Stop();station.Start();
 assert(station.Connect("third-net","test-password"));pump();
 assert(radio_connects==3);
 assert(std::string(reinterpret_cast<char*>(last_config.sta.ssid))=="third-net"); // No stale request after stop/start.
 join_current();
 configure_result=ESP_FAIL;assert(station.Connect("failed-net","test-password"));pump();
 configure_result=ESP_OK;assert(station.Connect("recovery-net","test-password"));pump();
 assert(radio_connects==4); // Backend failure releases admission for another request.
 assert(!station.Connect("", "password"));
 assert(!station.Connect(std::string(33,'x'),"password"));
 }
 {
 // A UI refresh can consume the completion of a background scan. Both
 // callers must receive the same results, and saved APs must still join.
 auto& saved=SsidManager::GetInstance();
 saved.AddSsid("doit-6","saved-password");
 WifiStation station;station.Start();
 visible_ssid="doit-6";
 wait_hook=[]{deliver(WIFI_EVENT,WIFI_EVENT_SCAN_DONE,nullptr);};
 std::vector<WifiNetwork> networks;
 const int before=radio_connects, reads=scan_record_reads, writes=saves;
 assert(station.ScanNetworks(&networks,true));
 assert(networks.size()==1 && networks[0].ssid=="doit-6");
 assert(radio_connects==before+1); // Regression: previously only the list updated.
 assert(scan_record_reads==reads+1); // ESP scan records have a single consumer.
 assert(saves==writes); // Reconnecting must reuse, not rewrite, credentials.
 assert(std::string(reinterpret_cast<char*>(last_config.sta.password))=="saved-password");
 const int scans=radio_scans;
 assert(station.ScanNetworks(&networks,true) && radio_scans==scans);
 join_current();
 assert(station.ScanNetworks(&networks,true));
 assert(station.IsConnected() && radio_connects==before+1);
 }
 {
 // A refresh finding no saved AP must leave a future background attempt.
 WifiStation station;station.Start();visible_ssid="unknown-hotspot";
 std::vector<WifiNetwork> networks;
 const int joins=radio_connects,retries=scan_rearms;
 assert(station.ScanNetworks(&networks,true));
 assert(radio_connects==joins && scan_rearms==retries+1);
 visible_ssid.clear();
 assert(station.ScanNetworks(&networks,true) && networks.empty());
 assert(radio_connects==joins && scan_rearms==retries+2);
 visible_ssid="doit-6";
 assert(station.ScanNetworks(&networks,true) && radio_connects==joins+1);
 }
 {
 // Losing a healthy link must mark each re-association as in flight.
 // Otherwise the next disconnect is discarded and automatic recovery stops.
 WifiStation station;station.Start();int notifications=0;
 station.OnDisconnected([&](int){++notifications;});
 assert(station.Connect("doit-6","saved-password"));pump();
 join_current();
 const int joins=radio_connects,retries=scan_rearms;
 wifi_event_sta_disconnected_t lost{203};
 for(int i=0;i<5;++i){lose_link(lost);assert(radio_connects==joins+i+1);}
 lose_link(lost);
 assert(radio_connects==joins+5&&scan_rearms==retries+1&&notifications==1);
 visible_ssid="doit-6";wait_hook=[]{deliver(WIFI_EVENT,WIFI_EVENT_SCAN_DONE,nullptr);};
 std::vector<WifiNetwork> networks;
 assert(station.ScanNetworks(&networks,true)&&radio_connects==joins+6);
 join_current();assert(station.IsConnected());
 // An immediate driver error produces no later disconnect event. It must
 // re-arm scanning instead of leaving the admission flag stuck forever.
 const int rearmed=scan_rearms,attempts=radio_connects;connect_result=ESP_FAIL;
 lose_link(lost);connect_result=ESP_OK;
 assert(radio_connects==attempts+1&&scan_rearms==rearmed+1);
 assert(station.ScanNetworks(&networks,true)&&radio_connects==attempts+2);
 // Exhaust the new attempt, then fail automatic configuration/start calls.
 for(int i=0;i<6;++i)lose_link(lost);
 const int before_auto=radio_connects,before_timer=scan_rearms;
 configure_result=ESP_FAIL;
 assert(station.ScanNetworks(&networks,true));configure_result=ESP_OK;
 assert(radio_connects==before_auto&&scan_rearms==before_timer+1);
 connect_result=ESP_FAIL;
 assert(station.ScanNetworks(&networks,true));connect_result=ESP_OK;
 assert(radio_connects==before_auto+1&&scan_rearms==before_timer+2);
 assert(station.ScanNetworks(&networks,true)&&radio_connects==before_auto+2);
 }
 {
 WifiStation station; station.Start();
 assert(station.Connect("old-network","old-password")); pump();
 join_current();
 const int joins=radio_connects;
 SsidManager::GetInstance().AddSsid("selected-network","new-password");
 assert(station.ConnectSaved("selected-network"));
 // Deliver the control request while keeping its asynchronous leave queued.
 auto control=events.front(); events.erase(events.begin());
 deliver(control.base,control.id,control.data.data());
 assert(radio_connects==joins);
 assert(std::string(reinterpret_cast<char*>(last_config.sta.ssid))=="old-network");
 ip_event_got_ip_t old_ip{};deliver(IP_EVENT,IP_EVENT_STA_GOT_IP,&old_ip);
 assert(!station.Connect("other-network","password"));
 pump(); assert(radio_connects==joins+1);
 assert(std::string(reinterpret_cast<char*>(last_config.sta.password))=="new-password");
 assert(!station.IsConnected());
 wifi_event_sta_disconnected_t delayed{8};
 std::memcpy(delayed.ssid,"old-network",11); delayed.ssid_len=11;
 deliver(WIFI_EVENT,WIFI_EVENT_STA_DISCONNECTED,&delayed);
 assert(radio_connects==joins+1);
 deliver(IP_EVENT,IP_EVENT_STA_GOT_IP,&old_ip);
 assert(!station.IsConnected());
 join_current(); assert(station.IsConnected());
 assert(SsidManager::GetInstance().GetSsidList().front().ssid=="selected-network");
 assert(station.Connect("unreachable-network","unused")); pump();
 assert(nvs_strings.at("ssid")=="selected-network" && nvs_strings.at("password")=="new-password");
 assert(std::none_of(nvs_strings.begin(),nvs_strings.end(),[](const auto& value){return value.second=="unreachable-network";}));
 }
 {
 // A newly started station uses the last successful selection first. A failed
 // manual selection above did not displace it; retry exhaustion falls back.
 WifiStation station;station.Start();visible_ssid="old-network";weaker_ssid="selected-network";
 std::vector<WifiNetwork> networks;assert(station.ScanNetworks(&networks,true));
 assert(std::string(reinterpret_cast<char*>(last_config.sta.ssid))=="selected-network");
 wifi_event_sta_disconnected_t lost{203};
 for(int i=0;i<6;++i)lose_link(lost);
 assert(std::string(reinterpret_cast<char*>(last_config.sta.ssid))=="old-network");
 weaker_ssid.clear();
 }
 {
 WifiStation station;station.Start();
 std::vector<WifiNetwork> networks;assert(station.ScanNetworks(&networks,true));
 assert(std::string(reinterpret_cast<char*>(last_config.sta.ssid))=="old-network");
 }
 wait_hook={};
 {
 WifiStation station;station.Start();assert(station.Connect("radio-test","test"));pump();join_current();
 const auto joins=radio_connects;
 ap_query_result=ESP_FAIL;assert(station.GetRssi()==0);pump();
 assert(station.IsConnected() && radio_connects==joins);
 ap_query_result=ESP_ERR_WIFI_NOT_CONNECT;assert(station.GetRssi()==0);
 ap_query_result=ESP_OK;pump();
 assert(station.IsConnected() && radio_connects==joins);
 linked=false;assert(station.GetRssi()==0);assert(station.GetRssi()==0);pump();
 assert(!station.IsConnected() && radio_connects==joins+1);
 join_current();assert(station.IsConnected());
 }
 {
 WifiStation station; station.Start();
 assert(station.Connect("lch","old-key")); pump(); join_current();
 char target[33]{};
 WifiJoinFailure failure;
 const int joins=radio_connects, leaves=radio_disconnects;
 assert(station.Connect("doit-1","new-key"));
 defer_disconnect=true; pump();
 // The driver's queue accepted the leave, but the old AP is still live after 2 s.
 expire_timer();
 station.ReadJoinTarget(target,sizeof(target),&failure);
 assert(std::string(target)=="doit-1" && failure.cause==WifiJoinFailure::Cause::None);
 assert(radio_disconnects==leaves+1 && radio_connects==joins && station.IsConnected());
 wifi_event_sta_disconnected_t left{WIFI_REASON_ASSOC_LEAVE};
 defer_disconnect=false; lose_link(left);
 assert(radio_connects==joins+1 && radio_disconnects==leaves+1 && !station.IsConnected());
 join_current();
 // A busy command queue can reject a leave. Retry it, even when the first
 // status query is also unavailable, without starting a second join.
 disconnect_result=ESP_FAIL;
 assert(station.ConnectSaved("lch")); pump();
 assert(radio_disconnects==leaves+2 && radio_connects==joins+1);
 disconnect_result=ESP_OK; ap_query_result=ESP_FAIL;
 expire_timer(); ap_query_result=ESP_OK;
 assert(radio_disconnects==leaves+3 && radio_connects==joins+2);
 join_current();
 // Only a confirmed detach can substitute for a missing leave event.
 drop_leave_event=true;
 assert(station.ConnectSaved("doit-1")); pump();
 ap_query_result=ESP_FAIL; expire_timer();
 assert(radio_connects==joins+2 && radio_disconnects==leaves+4);
 ap_query_result=ESP_OK; expire_timer(); join_current();
 assert(radio_connects==joins+3 && radio_disconnects==leaves+4 && station.GetSsid()=="doit-1");
 drop_leave_event=false;
 // A truly stuck radio reports a bounded failure and keeps its previous link.
 defer_disconnect=true;
 assert(station.ConnectSaved("lch")); pump();
 for(int i=0;i<6;++i)expire_timer();
 station.ReadJoinTarget(target,sizeof(target),&failure);
 assert(!*target && failure.cause==WifiJoinFailure::Cause::SwitchFailed && failure.code==ESP_ERR_TIMEOUT);
 assert(!timer_delay && station.IsConnected() && radio_disconnects==leaves+5 && radio_connects==joins+3);
 defer_disconnect=false;
 assert(station.ConnectSaved("lch")); pump(); join_current();
 assert(station.IsConnected() && station.GetSsid()=="lch");
 }
 {
 auto& store=SsidManager::GetInstance();
 store.Clear();
 WifiStation station;station.Start();
 const int scans=radio_scans;
 deliver(WIFI_EVENT,WIFI_EVENT_STA_START,nullptr);
 assert(radio_scans==scans && !timer_delay);
 assert(station.ConnectSaved("forgotten-network"));pump();
 assert(!station.IsConnected() && !timer_delay);
 store.AddSsid("preferred","secret");
 store.AddSsid("fallback","other-secret");
 store.SetDefaultSsid("preferred","secret");
 visible_ssid="preferred";weaker_ssid="fallback";
 configure_result=ESP_FAIL;scan_start_result=ESP_FAIL;
 deliver(WIFI_EVENT,WIFI_EVENT_STA_START,nullptr);
 configure_result=ESP_OK;
 assert(timer_delay);
 scan_start_result=ESP_OK;
 expire_timer();
 deliver(WIFI_EVENT,WIFI_EVENT_SCAN_DONE,nullptr);
 assert(std::string(reinterpret_cast<char*>(last_config.sta.ssid))=="preferred");
 wifi_event_sta_disconnected_t bad_auth{WIFI_REASON_AUTH_FAIL};
 lose_link(bad_auth);
 lose_link(bad_auth);
 assert(std::string(reinterpret_cast<char*>(last_config.sta.ssid))=="fallback");
 join_current();
 // A Hosted switch still proceeds if its leave event is lost.
 drop_leave_event=true;
 assert(station.ConnectSaved("preferred"));pump();
 assert(timer_delay==2000000);
 expire_timer();
 assert(std::string(reinterpret_cast<char*>(last_config.sta.ssid))=="preferred");
 // No DHCP result must release the selection for another request.
 assert(timer_delay==30000000);
 expire_timer();
 assert(timer_delay>0 && !station.IsConnected());
 assert(station.ConnectSaved("fallback"));pump();join_current();
 drop_leave_event=false;
 assert(station.IsConnected());
 }
 {
 // Association without DHCP must still try the next saved AP.
 WifiStation station;station.Start();
 deliver(WIFI_EVENT,WIFI_EVENT_STA_START,nullptr);
 assert(timer_delay==12000000);
 expire_timer();pump(); // The preferred AP did not associate; survey the alternatives.
 deliver(WIFI_EVENT,WIFI_EVENT_SCAN_DONE,nullptr);
 assert(std::string(reinterpret_cast<char*>(last_config.sta.ssid))=="fallback");
 assert(timer_delay==30000000);
 expire_timer();
 assert(timer_delay==1000000);
 expire_timer();
 assert(std::string(reinterpret_cast<char*>(last_config.sta.ssid))=="preferred");
 join_current();
 assert(station.IsConnected() && !timer_delay);
 }
 {
 auto& store=SsidManager::GetInstance();
 store.Clear();
 store.AddSsid("a","pass-a");store.AddSsid("b","pass-b");store.AddSsid("c","pass-c");
 const auto snapshot=store.GetSsidList();
 store.SetDefaultSsid("a","pass-a");
 assert(snapshot[0].ssid=="c" && snapshot[1].ssid=="b" && snapshot[2].ssid=="a");
 assert(store.RemoveSsid(snapshot[1].ssid) && !store.RemoveSsid(snapshot[1].ssid));
 std::thread selecting([&] {
   for(int i=0;i<250;++i) {
     const std::string chosen=i%2?"c":"a";
     store.SetDefaultSsid(chosen,"pass-"+chosen);
   }
 });
 for(int i=0;i<250;++i) {
   const auto view=store.GetSsidList();
   assert(view.size()==2 && view[0].ssid!=view[1].ssid);
   for(const auto& saved:view) assert(saved.ssid!="b" && saved.password=="pass-"+saved.ssid);
 }
 selecting.join();
 assert(nvs_strings.at("ssid")=="c" && !nvs_strings.count("ssid2"));
 }
 {
 auto& store=SsidManager::GetInstance();store.Clear();store.AddSsid("hidden","test-key");
 WifiStation station;station.Start();
 const int scans=radio_scans, joins=radio_connects;
 deliver(WIFI_EVENT,WIFI_EVENT_STA_START,nullptr);
 assert(radio_scans==scans && radio_connects==joins+1 && !last_config.sta.channel);
 assert(std::string(reinterpret_cast<char*>(last_config.sta.ssid))=="hidden");
 join_current();assert(station.IsConnected() && radio_scans==scans);
 std::strcpy(reinterpret_cast<char*>(active_ap.ssid),"hidden");
 active_ap.authmode=WIFI_AUTH_OPEN;active_ap.primary=6;
 WifiConnectedAp details;
 assert(station.GetConnectedAccessPoint(&details) && details.used_password && details.record.authmode!=WIFI_AUTH_OPEN);
 visible_ssid=weaker_ssid="hidden";primary_channel=11;secondary_channel=6;
 deliver(WIFI_EVENT,WIFI_EVENT_SCAN_DONE,nullptr);
 assert(station.GetConnectedAccessPoint(&details) && details.bssid_from_scan && details.record.bssid[5]==2);
 primary_channel=6;
 deliver(WIFI_EVENT,WIFI_EVENT_SCAN_DONE,nullptr);
 assert(station.GetConnectedAccessPoint(&details) && !details.bssid_from_scan && !details.record.bssid[5]);
 active_ap.bssid[5]=9;
 assert(station.GetConnectedAccessPoint(&details) && !details.bssid_from_scan && details.record.bssid[5]==9);
 primary_channel=secondary_channel=1;weaker_ssid.clear();
 active_ap={};
 }
 {
 WifiStation station;station.Start();
 const int scans=radio_scans;
 deliver(WIFI_EVENT,WIFI_EVENT_STA_START,nullptr);
 wifi_event_sta_disconnected_t absent{WIFI_REASON_NO_AP_FOUND};lose_link(absent);
 assert(radio_scans==scans+1);
 visible_ssid.clear();weaker_ssid.clear();
 wait_hook=[]{deliver(WIFI_EVENT,WIFI_EVENT_SCAN_DONE,nullptr);};
 std::vector<WifiNetwork> networks;
 assert(station.ScanNetworks(&networks,true) && networks.empty() && radio_scans==scans+1);
 assert(station.ScanNetworks(&networks,false) && networks.empty() && radio_scans==scans+1);
 fake_now+=16000000;
 visible_ssid="hidden";
 wait_hook=[]{wifi_event_sta_scan_done_t aborted{1};deliver(WIFI_EVENT,WIFI_EVENT_SCAN_DONE,&aborted);};
 assert(!station.ScanNetworks(&networks,false) && radio_scans==scans+2);
 wait_hook=[]{deliver(WIFI_EVENT,WIFI_EVENT_SCAN_DONE,nullptr);};
 assert(station.ScanNetworks(&networks,true) && networks.size()==1 && radio_scans==scans+3);
 assert(networks[0].channel==1 && last_config.sta.channel==1 && !last_config.sta.bssid_set);
 }
 {
 auto& saved = SsidManager::GetInstance(); saved.Clear();
 saved.AddSsid("fallback", "stored");
 WifiStation station; station.Start();
 char target[33]{};
 WifiJoinFailure failure;
 using Cause = WifiJoinFailure::Cause;
 auto check = [&](const char* ssid, Cause reason, int code = 0) {
   station.ReadJoinTarget(target, sizeof(target), &failure);
   assert(std::string(failure.ssid) == ssid && failure.cause == reason && failure.code == code);
 };
 assert(station.Connect("manual", "incorrect")); pump();
 wifi_event_sta_disconnected_t auth{WIFI_REASON_AUTH_FAIL};
 lose_link(auth);
 check("", Cause::None);
 assert(std::string(target)=="manual");
 lose_link(auth);
 check("manual", Cause::Disconnected, WIFI_REASON_AUTH_FAIL);
 visible_ssid = "fallback"; weaker_ssid.clear();
 deliver(WIFI_EVENT, WIFI_EVENT_SCAN_DONE, nullptr);
 join_current();
 check("manual", Cause::Disconnected, WIFI_REASON_AUTH_FAIL); // Fallback must not hide the user's result.
 assert(station.Connect("manual", "replacement")); pump();
 check("", Cause::None);
 wifi_event_sta_connected_t ap{};
 std::memcpy(ap.ssid, "manual", 6); ap.ssid_len = 6;
 deliver(WIFI_EVENT, WIFI_EVENT_STA_CONNECTED, &ap);
 expire_timer();
 check("manual", Cause::DhcpTimeout);
 assert(station.Connect("manual", "replacement")); pump();
 expire_timer();
 check("manual", Cause::AssociationTimeout);
 assert(station.ConnectSaved("removed")); pump();
 check("removed", Cause::CredentialsMissing);
 fail_post=true; assert(!station.Connect("rejected", "test")); fail_post=false;
 check("removed", Cause::CredentialsMissing);
 assert(station.Connect("manual", "replacement")); pump();
 wifi_event_sta_disconnected_t other{199};
 lose_link(other);
 check("", Cause::None);
 join_current(); check("", Cause::None);
 station.Stop(); check("", Cause::None);
 }
 {
 // A picker opened as the radio switches from provisioning to STA must
 // survive both the deferred START event and the first saved-network join.
 auto& saved = SsidManager::GetInstance(); saved.Clear();
 saved.AddSsid("preferred", "fixture");
 WifiStation station; station.Start(); visible_ssid="neighbour"; weaker_ssid.clear();
 const int scans=radio_scans; int phase=0;
 wait_hook=[&]{
   if (phase==0) {assert(radio_scans==scans); deliver(WIFI_EVENT,WIFI_EVENT_STA_START,nullptr);}
   else if (phase==1) {assert(radio_scans==scans); join_current();}
   else {assert(phase==2 && radio_scans==scans+1); deliver(WIFI_EVENT,WIFI_EVENT_SCAN_DONE,nullptr);}
   ++phase;
 };
 std::vector<WifiNetwork> list;
 assert(station.ScanNetworks(&list,false,true) && phase==3);
 assert(list.size()==1 && list[0].ssid=="neighbour");
 wait_hook={};station.Stop();
 assert(!station.ScanNetworks(&list,true,true) && radio_scans==scans+1);
 station.Start(); // Previous START must not unlock this new session.
 assert(!station.ScanNetworks(&list,true,true) && radio_scans==scans+1);
 deliver(WIFI_EVENT,WIFI_EVENT_STA_START,nullptr);
 assert(!station.ScanNetworks(&list,true,true) && radio_scans==scans+1); // bounded wait, no scan during join
 }
 assert(registrations.empty());
 puts("Station: picker startup and stop, credential switching, scan ownership, retries and DHCP fallback passed");
}
'''


def main():
    component = Path(__file__).resolve().parents[1]
    with tempfile.TemporaryDirectory(prefix='pxa-wifi-test-') as temp:
        out = Path(temp)
        (out / 'fake.h').write_text(STUB)
        headers = ['esp_event.h', 'esp_timer.h', 'esp_netif.h', 'esp_wifi.h',
                   'esp_wifi_types_generic.h', 'esp_log.h', 'esp_system.h',
                   'nvs.h', 'nvs_flash.h', 'freertos/FreeRTOS.h', 'freertos/event_groups.h']
        for header in headers:
            target = out / header
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_text('#include "fake.h"\n')
        (out / 'test.cpp').write_text(TEST)
        subprocess.run([os.environ.get('CXX', 'clang++'), '-std=c++17', '-pthread', '-g',
                        '-fsanitize=address,undefined', '-I', str(out),
                        '-I', str(component / 'include'),
                        str(component / 'wifi_station.cc'), str(component / 'ssid_manager.cc'), str(out / 'test.cpp'),
                        '-o', str(out / 'test')], check=True)
        subprocess.run([str(out / 'test')], check=True)


if __name__ == '__main__':
    main()

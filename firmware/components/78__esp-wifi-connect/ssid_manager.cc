#include "ssid_manager.h"

#include <algorithm>
#include <iterator>
#include <esp_log.h>
#include <nvs_flash.h>

#define TAG "SsidManager"
#define NVS_NAMESPACE "wifi"
#define MAX_WIFI_SSID_COUNT 10

SsidManager::SsidManager() {
    LoadFromNvs();
}

SsidManager::~SsidManager() {
}

std::vector<SsidItem> SsidManager::GetSsidList() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return ssid_list_;
}

std::vector<std::string> SsidManager::GetSsidNames() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<std::string> names;
    names.reserve(ssid_list_.size());
    for (const auto& item : ssid_list_) names.push_back(item.ssid);
    return names;
}

bool SsidManager::FindPassword(const std::string& ssid, std::string& password) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto item = std::find_if(ssid_list_.begin(), ssid_list_.end(),
        [&](const SsidItem& saved) { return saved.ssid == ssid; });
    if (item == ssid_list_.end()) return false;
    password = item->password;
    return true;
}

bool SsidManager::Empty() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return ssid_list_.empty();
}

void SsidManager::Clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    ssid_list_.clear();
    SaveToNvs();
}

void SsidManager::LoadFromNvs() {
    ssid_list_.clear();

    // Load ssid and password from NVS from namespace "wifi"
    // ssid, ssid1, ssid2, ... ssid9
    // password, password1, password2, ... password9
    nvs_handle_t nvs_handle;
    auto ret = nvs_open(NVS_NAMESPACE, NVS_READONLY, &nvs_handle);
    if (ret != ESP_OK) {
        // The namespace doesn't exist, just return
        ESP_LOGW(TAG, "NVS namespace %s doesn't exist", NVS_NAMESPACE);
        return;
    }
    for (int i = 0; i < MAX_WIFI_SSID_COUNT; i++) {
        std::string ssid_key = "ssid";
        if (i > 0) {
            ssid_key += std::to_string(i);
        }
        std::string password_key = "password";
        if (i > 0) {
            password_key += std::to_string(i);
        }
        
        char ssid[33];
        char password[65];
        size_t length = sizeof(ssid);
        if (nvs_get_str(nvs_handle, ssid_key.c_str(), ssid, &length) != ESP_OK) {
            continue;
        }
        length = sizeof(password);
        if (nvs_get_str(nvs_handle, password_key.c_str(), password, &length) != ESP_OK) {
            continue;
        }
        ssid_list_.push_back({ssid, password});
    }
    nvs_close(nvs_handle);
}

void SsidManager::SaveToNvs() {
    nvs_handle_t nvs_handle;
    ESP_ERROR_CHECK(nvs_open(NVS_NAMESPACE, NVS_READWRITE, &nvs_handle));
    for (int i = 0; i < MAX_WIFI_SSID_COUNT; i++) {
        std::string ssid_key = "ssid";
        if (i > 0) {
            ssid_key += std::to_string(i);
        }
        std::string password_key = "password";
        if (i > 0) {
            password_key += std::to_string(i);
        }
        
        if (i < ssid_list_.size()) {
            nvs_set_str(nvs_handle, ssid_key.c_str(), ssid_list_[i].ssid.c_str());
            nvs_set_str(nvs_handle, password_key.c_str(), ssid_list_[i].password.c_str());
        } else {
            nvs_erase_key(nvs_handle, ssid_key.c_str());
            nvs_erase_key(nvs_handle, password_key.c_str());
        }
    }
    nvs_commit(nvs_handle);
    nvs_close(nvs_handle);
}

void SsidManager::AddSsid(const std::string& ssid, const std::string& password) {
    StoreSsid(ssid, password, false);
}

void SsidManager::SetDefaultSsid(const std::string& ssid, const std::string& password) {
    StoreSsid(ssid, password, true);
}

void SsidManager::StoreSsid(const std::string& ssid, const std::string& password, bool preferred) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto item = std::find_if(ssid_list_.begin(), ssid_list_.end(),
        [&](const SsidItem& saved) { return saved.ssid == ssid; });
    if (item == ssid_list_.end()) {
        if (ssid_list_.size() >= MAX_WIFI_SSID_COUNT) ssid_list_.pop_back();
        ssid_list_.insert(ssid_list_.begin(), {ssid, password});
    } else {
        if (item->password == password && (!preferred || item == ssid_list_.begin())) return;
        item->password = password;
        if (preferred) std::rotate(ssid_list_.begin(), item, std::next(item));
    }
    SaveToNvs();
}

void SsidManager::RemoveSsid(int index) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (index < 0 || static_cast<size_t>(index) >= ssid_list_.size()) {
        ESP_LOGW(TAG, "Invalid index %d", index);
        return;
    }
    ssid_list_.erase(ssid_list_.begin() + index);
    SaveToNvs();
}

bool SsidManager::RemoveSsid(const std::string& ssid) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto item = std::find_if(ssid_list_.begin(), ssid_list_.end(),
        [&](const SsidItem& saved) { return saved.ssid == ssid; });
    if (item == ssid_list_.end()) return false;
    ssid_list_.erase(item);
    SaveToNvs();
    return true;
}

void SsidManager::SetDefaultSsid(int index) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (index <= 0 || static_cast<size_t>(index) >= ssid_list_.size()) return;
    auto item = ssid_list_.begin() + index;
    std::rotate(ssid_list_.begin(), item, std::next(item));
    SaveToNvs();
}

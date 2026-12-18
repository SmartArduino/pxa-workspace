// SPDX-License-Identifier: Apache-2.0
#include "profiles.h"
#include <nvs.h>
#include <cstdio>
#include <cstring>

namespace pxa_wifi {
namespace {
struct Handle {
    nvs_handle_t value = 0;
    ~Handle() {
        if (value)
            nvs_close(value);
    }
};
struct Record {
    uint32_t rank;
    Credentials credentials;
    uint8_t reserved[2];
    ~Record() { credentials.Clear(); }
};
static_assert(sizeof(Record) == 104);
struct Keys {
    char record[12], name[8], password[12];
    explicit Keys(unsigned slot) {
        snprintf(record, sizeof(record), "pxa_v1_%u", slot);
        snprintf(name, sizeof(name), slot ? "ssid%u" : "ssid", slot);
        snprintf(password, sizeof(password), slot ? "password%u" : "password", slot);
    }
};

// Missing slots are normal. A read error is not permission to overwrite an
// unknown network. A zero rank is a tombstone, including after power loss
// between publishing the new entry and removing the legacy keys.
esp_err_t Read(nvs_handle_t handle, unsigned slot, Record& row) {
    Keys keys(slot);
    size_t n = sizeof(row);
    auto status = nvs_get_blob(handle, keys.record, &row, &n);
    if (status == ESP_OK) {
        if (n != sizeof(row) || row.credentials.ssid[32] || row.credentials.password[64] ||
            (row.rank && !row.credentials.ssid[0]))
            return ESP_FAIL;
        return ESP_OK;
    }
    if (status != ESP_ERR_NVS_NOT_FOUND)
        return status;
    n = sizeof(row.credentials.ssid);
    status = nvs_get_str(handle, keys.name, row.credentials.ssid, &n);
    if (status != ESP_OK || !row.credentials.ssid[0])
        return status;
    n = sizeof(row.credentials.password);
    status = nvs_get_str(handle, keys.password, row.credentials.password, &n);
    if (status == ESP_OK)
        row.rank = Profiles::capacity - slot;
    return status;
}
} // namespace

bool Credentials::Assign(const char* name, const char* secret) {
    if (!name || !name[0] || !secret)
        return false;
    const auto n = strnlen(name, sizeof(ssid)), p = strnlen(secret, sizeof(password));
    if (n == sizeof(ssid) || p == sizeof(password))
        return false;
    Clear();
    memcpy(ssid, name, n);
    memcpy(password, secret, p);
    return true;
}
void Credentials::Clear() {
    volatile char* p = reinterpret_cast<volatile char*>(this);
    for (size_t i = 0; i < sizeof(*this); ++i)
        p[i] = 0;
}

bool Profiles::Load() {
    ready_ = false;
    count_ = 0;
    Handle handle;
    auto status = nvs_open("wifi", NVS_READONLY, &handle.value);
    if (status == ESP_ERR_NVS_NOT_FOUND)
        return ready_ = true;
    if (status != ESP_OK)
        return false;
    for (unsigned i = 0; i < capacity; ++i) {
        Record row{};
        status = Read(handle.value, i, row);
        if (status == ESP_ERR_NVS_NOT_FOUND)
            continue;
        if (status != ESP_OK) {
            count_ = 0;
            return false;
        }
        if (!row.rank)
            continue;
        // Insert directly into a small, ordered index (at most ten slots).
        size_t pos = count_++;
        while (pos && entries_[pos - 1].rank < row.rank) {
            entries_[pos] = entries_[pos - 1];
            --pos;
        }
        auto& e = entries_[pos];
        e.rank = row.rank;
        e.slot = i;
        memcpy(e.name, row.credentials.ssid, sizeof(e.name));
    }
    ready_ = true;
    return true;
}

size_t Profiles::Find(const char* name) const {
    for (size_t i = 0; i < count_; ++i)
        if (strcmp(entries_[i].name, name) == 0)
            return i;
    return count_;
}

bool Profiles::Lookup(const char* name, Credentials& result) const {
    const size_t i = Find(name);
    Handle handle;
    Record row{};
    if (i == count_ || nvs_open("wifi", NVS_READONLY, &handle.value) != ESP_OK ||
        Read(handle.value, entries_[i].slot, row) != ESP_OK || !row.rank ||
        strcmp(name, row.credentials.ssid))
        return false;
    result = row.credentials;
    return true;
}

bool Profiles::Forget(const char* name) {
    Credentials key;
    return key.Assign(name, "") && Commit(key, true);
}
bool Profiles::Prefer(const Credentials& profile) {
    return Commit(profile, false);
}

bool Profiles::Commit(const Credentials& profile, bool remove) {
    if (!ready_ || !profile.ssid[0])
        return false;
    size_t i = Find(profile.ssid);
    if (remove && i == count_)
        return false;
    const uint32_t newest = count_ ? entries_[0].rank : capacity;
    if (!remove && newest == UINT32_MAX)
        return false;
    Handle handle;
    if (nvs_open("wifi", NVS_READWRITE, &handle.value) != ESP_OK)
        return false;
    unsigned slot = 0;
    if (i < count_) {
        slot = entries_[i].slot;
        if (!remove && i == 0) {
            Record old{};
            if (Read(handle.value, slot, old) != ESP_OK)
                return false;
            if (!strcmp(old.credentials.password, profile.password))
                return true;
        }
    } else if (count_ == capacity) {
        slot = entries_[--i].slot;
    } else {
        unsigned occupied = 0;
        for (size_t k = 0; k < count_; ++k)
            occupied |= 1u << entries_[k].slot;
        while (occupied & (1u << slot))
            ++slot;
    }
    Record row{};
    if (!remove) {
        row.rank = newest + 1;
        row.credentials = profile;
    }
    Keys keys(slot);
    if (nvs_set_blob(handle.value, keys.record, &row, sizeof(row)) != ESP_OK ||
        nvs_commit(handle.value) != ESP_OK)
        return false;

    if (remove) {
        for (size_t k = i + 1; k < count_; ++k)
            entries_[k - 1] = entries_[k];
        --count_;
    } else {
        if (i == count_)
            ++count_;
        for (size_t k = i; k > 0; --k)
            entries_[k] = entries_[k - 1];
        entries_[0] = {row.rank, static_cast<uint8_t>(slot), {}};
        memcpy(entries_[0].name, profile.ssid, sizeof(profile.ssid));
    }
    // The new record is authoritative even if legacy cleanup is interrupted.
    const auto name_status = nvs_erase_key(handle.value, keys.name);
    const auto pass_status = nvs_erase_key(handle.value, keys.password);
    if (name_status == ESP_OK || pass_status == ESP_OK)
        (void)nvs_commit(handle.value);
    return true;
}
} // namespace pxa_wifi

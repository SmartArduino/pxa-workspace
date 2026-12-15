// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <cstddef>
#include <cstdint>

namespace pxa_wifi {
struct Credentials {
    char ssid[33]{};
    char password[65]{};
    bool Assign(const char* name, const char* secret);
    void Clear();
};

// Only names, order and stable slot numbers are resident. A change to the
// preferred network replaces one NVS entry, not the entire saved list.
class Profiles {
public:
    static constexpr size_t capacity = 10;
    bool Load();
    size_t Count() const { return count_; }
    const char* Name(size_t index) const { return entries_[index].name; }
    bool Lookup(const char* name, Credentials& result) const;
    bool Prefer(const Credentials& profile);
    bool Forget(const char* name);

private:
    struct Entry {
        uint32_t rank;
        uint8_t slot;
        char name[33];
    };
    Entry entries_[capacity]{};
    size_t count_ = 0;
    bool ready_ = false;
    size_t Find(const char* name) const;
    bool Commit(const Credentials& profile, bool remove);
};
} // namespace pxa_wifi

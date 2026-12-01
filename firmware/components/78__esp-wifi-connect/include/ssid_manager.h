#ifndef SSID_MANAGER_H
#define SSID_MANAGER_H

#include <mutex>
#include <string>
#include <vector>

struct SsidItem {
    std::string ssid;
    std::string password;
};

class SsidManager {
public:
    static SsidManager& GetInstance() {
        static SsidManager instance;
        return instance;
    }

    void AddSsid(const std::string& ssid, const std::string& password);
    void RemoveSsid(int index);
    bool RemoveSsid(const std::string& ssid);
    void SetDefaultSsid(int index);
    void SetDefaultSsid(const std::string& ssid, const std::string& password);
    void Clear();
    std::vector<SsidItem> GetSsidList() const;
    std::vector<std::string> GetSsidNames() const;
    bool FindPassword(const std::string& ssid, std::string& password) const;
    bool Empty() const;

private:
    SsidManager();
    ~SsidManager();

    void LoadFromNvs();
    void SaveToNvs();

    void StoreSsid(const std::string& ssid, const std::string& password, bool preferred);

    mutable std::mutex mutex_;
    std::vector<SsidItem> ssid_list_;
};

#endif // SSID_MANAGER_H

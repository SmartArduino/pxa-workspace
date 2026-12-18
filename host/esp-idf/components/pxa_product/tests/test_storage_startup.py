#!/usr/bin/env python3
"""Exercise the production optional-primary mount policy without a board."""
import os
from pathlib import Path
import subprocess
import tempfile

from test_startup import function

FIXTURE = r'''
#include <cassert>
#include <algorithm>
#include <cstddef>
#include <cstring>
#include <cstdio>
#include "pxa/pxa_esp_storage.h"
using esp_err_t=int;
constexpr int ESP_OK=0,ESP_FAIL=-1,ESP_ERR_INVALID_STATE=1;
constexpr int ESP_PARTITION_TYPE_DATA=1,ESP_PARTITION_SUBTYPE_DATA_LITTLEFS=2;
const char* label="assets";
#define CONFIG_PXA_STORAGE_PARTITION_LABEL label
#define CONFIG_PXA_MOUNT_POINT "/pxa"
#define kTag "mount-test"
#define ESP_LOGI(...) ((void)0)
#define ESP_LOGW(...) ((void)0)
struct esp_partition_t { unsigned erase_size; uint32_t size; } partition{4096, 2200};
struct esp_vfs_littlefs_conf_t {
    const char* base_path;
    const char* partition_label;
    const esp_partition_t* partition;
    bool format_if_mount_failed,read_only,dont_mount,grow_on_mount;
};
bool present=true,mounted=false;
unsigned probes=0,attempts=0,registrations=0;
unsigned format_attempts=0;
int result=ESP_OK;
#ifdef CONFIG_PXA_STORAGE_GROW_ON_MOUNT
constexpr bool grow=true;
bool read_fails=false;
size_t written_byte=0;
int esp_partition_read_raw(const esp_partition_t* p,size_t offset,void* data,size_t size) {
    assert(p==&partition && offset+size<=p->size);
    if(read_fails)return ESP_FAIL;
    std::memset(data,0xff,size);
    if(written_byte>=offset && written_byte<offset+size)
        static_cast<unsigned char*>(data)[written_byte-offset]=0;
    return ESP_OK;
}
#else
constexpr bool grow=false;
#endif
const esp_partition_t* esp_partition_find_first(int type,int subtype,const char* name) {
    assert(type==ESP_PARTITION_TYPE_DATA && subtype==ESP_PARTITION_SUBTYPE_DATA_LITTLEFS);
    assert(!strcmp(name,"assets"));++probes;return present?&partition:nullptr;
}
bool esp_littlefs_mounted(const char* name) { assert(!strcmp(name,"assets"));return mounted; }
int esp_vfs_littlefs_register(const esp_vfs_littlefs_conf_t* config) {
    ++attempts;assert(!strcmp(config->base_path,"/pxa") && !strcmp(config->partition_label,"assets"));
    assert(!config->partition && !config->read_only && !config->dont_mount && config->grow_on_mount==grow);
    if(config->format_if_mount_failed) {
        assert(grow);
        ++format_attempts;mounted=true;
        return ESP_OK;
    }
    if(result==ESP_OK) mounted=true;
    return result;
}
bool capacity_available=true;
unsigned usage_scans=0;
int esp_efuse_mac_get_default(uint8_t* mac) { std::memset(mac, 1, 6);return ESP_OK; }
int esp_littlefs_info(const char* name, size_t* capacity, size_t* used) {
    assert(!strcmp(name,"assets") && capacity);
    if(!capacity_available)return ESP_FAIL;
    *capacity=1024*1024;
    if(used) { ++usage_scans;*used=4096; }
    return ESP_OK;
}
pxa_esp_storage_space_fn query_space=nullptr;
pxa_status_t pxa_esp_storage_register_volume_cached(
        const pxa_esp_storage_volume_config_t* config,uint64_t* epoch) {
    assert(config->total_bytes==(capacity_available?1024u*1024u:0));
    assert(config->space_known==(capacity_available?PXA_VOLUME_TOTAL_KNOWN:0));
    assert(config->query_space && !config->free_bytes);
    query_space=config->query_space;*epoch=1;++registrations;return PXA_STATUS_OK;
}
// PRODUCTION_REGISTER
// PRODUCTION_ERASE_CHECK
// PRODUCTION_MOUNT
int main() {
    assert(pxa_embed_register_littlefs()==PXA_STATUS_BAD_STATE && !registrations);
    label="";assert(MountPxaStorage() && !probes && !attempts && !registrations);
    label="assets";present=false;assert(MountPxaStorage() && probes==1 && !attempts && !registrations);
    present=true;result=ESP_FAIL;assert(MountPxaStorage() && attempts==1 && !registrations);
    result=ESP_ERR_INVALID_STATE;assert(MountPxaStorage() && attempts==2 && !registrations);
    mounted=true;assert(MountPxaStorage() && attempts==3 && registrations==1);
    result=ESP_OK;mounted=false;assert(MountPxaStorage() && attempts==4 && registrations==2);
    capacity_available=false;assert(MountPxaStorage() && registrations==3 && !usage_scans);
    capacity_available=true;
    uint64_t total=0,free_bytes=0;uint8_t known=0;
    assert(query_space(nullptr,"/pxa",&total,&free_bytes,&known)==PXA_STATUS_OK);
    assert(usage_scans==1 && total==1024*1024 && free_bytes==total-4096);
    assert(known==(PXA_VOLUME_TOTAL_KNOWN|PXA_VOLUME_FREE_KNOWN));
#ifdef CONFIG_PXA_STORAGE_GROW_ON_MOUNT
    result=ESP_FAIL;
    written_byte=partition.size-1;
    assert(MountPxaStorage() && format_attempts==0 && registrations==3);
    written_byte=partition.size;
    read_fails=true;
    assert(MountPxaStorage() && format_attempts==0 && registrations==3);
    read_fails=false;
    assert(MountPxaStorage() && format_attempts==1 && registrations==4);
#endif
    puts("Optional primary storage preserves existing data and registers only mounted volumes");
}
'''

RADIO_FIXTURE = r'''
#include <atomic>
#include <cassert>
#include <cstdint>
#include <thread>
#define ESP_LOGI(...) ((void)0)
struct Board {
    enum class SdMount { Idle, Requested, Claimed };
    std::atomic<SdMount> sd_mount_{SdMount::Idle};
    std::atomic<bool> wifi_init_done_{false};
    int64_t sd_power_on_at_us_ = 123;
    unsigned mounts=0;
    void MountSd(int64_t deadline) {assert(deadline==123 && wifi_init_done_);++mounts;}
    bool WaitForRadio() {return wifi_init_done_;}
    void CompleteRadioStartup();
    void MountRequestedSd();
    void PrepareCatalogStorage();
};
// PRODUCTION_HANDOFF
int main() {
    Board late;
    late.PrepareCatalogStorage();assert(!late.mounts);
    late.CompleteRadioStartup();late.PrepareCatalogStorage();assert(late.mounts==1);
    Board early;
    early.CompleteRadioStartup();early.PrepareCatalogStorage();assert(early.mounts==1);
    Board empty;empty.sd_power_on_at_us_=0;
    empty.PrepareCatalogStorage();empty.CompleteRadioStartup();assert(!empty.mounts);
    for(int i=0;i<100;++i) {
        Board racing;
        std::thread radio([&]{racing.CompleteRadioStartup();});
        racing.PrepareCatalogStorage();radio.join();assert(racing.mounts==1);
    }
}
'''

def main():
    directory=Path(__file__).resolve().parent
    integration=(directory.parent/'src/pxa_product.cc').read_text()
    source=FIXTURE.replace('// PRODUCTION_MOUNT',function(integration,'bool MountPxaStorage('))
    project=directory.parents[4]
    storage=(project/'host/esp-idf/components/pxa_embed/storage.c').read_text()
    source=source.replace('// PRODUCTION_REGISTER',function(storage,'static pxa_status_t primary_space(')
                          +'\n'+function(storage,'pxa_status_t pxa_embed_register_littlefs('))
    with tempfile.TemporaryDirectory(prefix='pxa-storage-startup-') as temporary:
        root=Path(temporary);unit=root/'startup.cpp';output=root/'startup'
        board=(project/'firmware/boards/espp4-a/src/espp4_a_board.cc').read_text()
        handoff='\n'.join(function(board,'void Board::'+name+'(') for name in
                          ('CompleteRadioStartup','MountRequestedSd','PrepareCatalogStorage'))
        unit.write_text(RADIO_FIXTURE.replace('// PRODUCTION_HANDOFF',handoff))
        subprocess.run([os.environ.get('CXX','clang++'),'-std=c++20','-pthread',str(unit),'-o',str(output)],check=True)
        subprocess.run([str(output)],check=True)
        grow_source=source.replace('// PRODUCTION_ERASE_CHECK',function(integration,'bool IsErasedPxaPartition('))
        for variant, flags in (
            (source, []),
            (grow_source, ['-DCONFIG_PXA_STORAGE_GROW_ON_MOUNT=1',
                           '-DCONFIG_PXA_STORAGE_FORMAT_IF_MOUNT_FAILED=1']),
        ):
            unit.write_text(variant)
            subprocess.run([os.environ.get('CXX','clang++'),'-std=c++20','-Wall','-Wextra','-Werror',
                '-fsanitize=address,undefined','-fno-omit-frame-pointer',*flags,
                '-I'+str(project/'host/esp-idf/components/pxa/include'),
                '-I'+str(project/'deps/pxa-system/libpxa/include'),str(unit),'-o',str(output)],check=True)
            subprocess.run([str(output)],check=True)

if __name__=='__main__':
    main()

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "pxa_esp_card_apps.h"
#include "pxa_esp_record_seal.h"
#include "pxa/pxa_esp_storage.h"
#include "pxa/esp/pxa_esp_posix_shim.h"
#include "esp_random.h"
#include "esp_log.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

static const int directory_flags=O_RDONLY|O_CLOEXEC|O_DIRECTORY|O_NOFOLLOW;

static pxa_status_t io_status(void) {
    return errno==ENOENT?PXA_STATUS_NOT_FOUND:
        errno==ENOSPC?PXA_STATUS_QUOTA_EXCEEDED:PXA_STATUS_IO_ERROR;
}

static pxa_status_t card_tag(void *context,pxa_bytes_t purpose,pxa_bytes_t binding,
    pxa_bytes_t body,uint8_t tag[32]) {
    (void)context;(void)purpose;
    static const uint8_t domain[]="card-app-consent/1";
    return pxa_esp_record_seal((pxa_bytes_t){domain,sizeof(domain)-1},binding,body,tag);
}

static pxa_status_t control_path(uint64_t epoch,const uint8_t publisher[32],const char *app,
    pxa_posix_app_home_t *home,pxa_volume_info_t *volume) {
    memset(home,0,sizeof(*home));
    pxa_status_t status=pxa_esp_storage_volume(epoch,volume);
    if(status!=PXA_STATUS_OK)return status;
    if(volume->state!=PXA_VOLUME_READY || volume->ambiguous ||
       !(volume->capabilities&PXA_VOLUME_REMOVABLE))return PXA_STATUS_UNAVAILABLE;
    status=pxa_esp_installations_locator(publisher,app,home->locator,sizeof(home->locator));
    if(status!=PXA_STATUS_OK)return status;
    uint8_t key[32];
    static const uint8_t purpose[]="card-app-home/1";
    status=pxa_esp_record_seal((pxa_bytes_t){purpose,sizeof(purpose)-1},
        (pxa_bytes_t){volume->id.bytes,16},(pxa_bytes_t){(uint8_t *)home->locator,strlen(home->locator)},key);
    if(status!=PXA_STATUS_OK)return status;
    char mount[PXA_ESP_STORAGE_PATH_BYTES],name[33];
    status=pxa_esp_storage_volume_path(epoch,mount,sizeof(mount));
    if(status!=PXA_STATUS_OK)return status;
    for(size_t i=0;i<16;++i)snprintf(name+i*2,3,"%02x",key[i]);
    int n=snprintf(home->home,sizeof(home->home),"%s/PXA/system/card-apps/%s",mount,name);
    return n>=0 && (size_t)n<sizeof(home->home)?PXA_STATUS_OK:PXA_STATUS_LIMIT_EXCEEDED;
}
static pxa_posix_install_record_auth_t authentication(const pxa_posix_app_home_t *home) {
    return (pxa_posix_install_record_auth_t){.binding={(const uint8_t *)home->locator,strlen(home->locator)},.make_tag=card_tag};
}
pxa_status_t pxa_esp_card_home(uint64_t epoch,const uint8_t publisher[32],const char *app,pxa_posix_app_home_t *home) {
    pxa_volume_info_t volume;
    pxa_status_t status=control_path(epoch,publisher,app,home,&volume);
    if(status!=PXA_STATUS_OK)return status;
    int fd=pxa_esp_open(home->home,directory_flags);
    if(fd<0)return io_status();
    pxa_posix_install_record_auth_t auth=authentication(home);
    status=pxa_posix_install_record_load_with_auth(fd,&volume.id,&auth,&home->record);
    if(pxa_esp_close(fd)!=0 && status==PXA_STATUS_OK)status=PXA_STATUS_IO_ERROR;
    if(status==PXA_STATUS_OK && (strcmp(app,home->record.app_id) ||
        memcmp(publisher,home->record.publisher_root,32)))status=PXA_STATUS_DENIED;
    return status;
}

static const char *const code_slots[]={"code.0","code.1"};

pxa_status_t pxa_esp_card_code_path(const pxa_posix_app_home_t *home,unsigned slot,char *path,size_t capacity) {
    if(slot>=sizeof(code_slots)/sizeof(code_slots[0]))return PXA_STATUS_INVALID_ARGUMENT;
    int n=snprintf(path,capacity,"%s/%s/package",home->home,code_slots[slot]);
    return n>=0 && (size_t)n<capacity?PXA_STATUS_OK:PXA_STATUS_LIMIT_EXCEEDED;
}

pxa_status_t pxa_esp_card_create_code_slot(const pxa_posix_app_home_t *home,unsigned slot) {
    if(slot>=sizeof(code_slots)/sizeof(code_slots[0]))return PXA_STATUS_INVALID_ARGUMENT;
    int fd=pxa_esp_open(home->home,directory_flags);
    if(fd<0)return io_status();
    pxa_status_t status=PXA_STATUS_OK;
    if(pxa_esp_mkdirat(fd,code_slots[slot],0700)!=0 || pxa_esp_fsync(fd)!=0)status=io_status();
    if(pxa_esp_close(fd)!=0 && status==PXA_STATUS_OK)status=PXA_STATUS_IO_ERROR;
    return status;
}

pxa_status_t pxa_esp_card_commit(const pxa_posix_app_home_t *home,uint64_t expected) {
    int fd=pxa_esp_open(home->home,directory_flags);
    if(fd<0)return io_status();
    pxa_posix_install_record_auth_t auth=authentication(home);
    pxa_status_t status=pxa_posix_install_record_commit_with_auth(fd,expected,&home->record,&auth);
    if(status!=PXA_STATUS_OK)ESP_LOGI("PxaCardApps","Commit %s: status=%ld errno=%d",home->locator,(long)status,errno);
    else {
        status=pxa_posix_install_record_mirror(fd,&home->record,&auth);
        if(status!=PXA_STATUS_OK)ESP_LOGI("PxaCardApps","Mirror %s: status=%ld errno=%d",home->locator,(long)status,errno);
    }
    if(pxa_esp_close(fd)!=0 && status==PXA_STATUS_OK)status=PXA_STATUS_IO_ERROR;
    return status;
}

/* This path is derived entirely from the local key and verified identity.
 * Sync every new directory before committing its first record. */
static pxa_status_t create_control(const char *path,uint64_t epoch) {
    const char *suffix=strstr(path,"/PXA/system/card-apps/");
    if(!suffix)return PXA_STATUS_INVALID_ARGUMENT;
    char parent[PXA_POSIX_APP_PATH_BYTES];
    size_t bytes=(size_t)(suffix-path)+4;
    memcpy(parent,path,bytes);parent[bytes]=0;
    int fd=pxa_esp_open(parent,directory_flags);
    if(fd<0)return io_status();
    const char *parts[]={"system","card-apps",strrchr(path,'/')+1};
    pxa_status_t status=PXA_STATUS_OK;
    for(size_t i=0;i<3;++i) {
        int next=pxa_esp_openat(fd,parts[i],directory_flags);
        if(next<0 && errno==ENOENT) {
            if(pxa_esp_mkdirat(fd,parts[i],0700)==0) {
                if(pxa_esp_fsync(fd)!=0) {status=io_status();ESP_LOGI("PxaCardApps","Sync parent of %s: errno=%d",parts[i],errno);break;}
            } else if(errno!=EEXIST) {
                int error=errno;
                status=io_status();
                /* FatFS maps an exhausted cluster chain to EACCES on mkdir. */
                if(error==EACCES) {
                    pxa_volume_info_t volume;
                    if(pxa_esp_storage_refresh_volume(epoch)==PXA_STATUS_OK &&
                       pxa_esp_storage_volume(epoch,&volume)==PXA_STATUS_OK &&
                       (volume.space_known&PXA_VOLUME_FREE_KNOWN)) {
                        ESP_LOGI("PxaCardApps","SD free=%llu allocation_unit=%u",
                                 (unsigned long long)volume.free_bytes,(unsigned)volume.allocation_unit);
                        if(volume.free_bytes<volume.allocation_unit)status=PXA_STATUS_QUOTA_EXCEEDED;
                    }
                }
                ESP_LOGI("PxaCardApps","Create %s: errno=%d",parts[i],error);break;
            }
            next=pxa_esp_openat(fd,parts[i],directory_flags);
        }
        if(next<0) {status=io_status();ESP_LOGI("PxaCardApps","Open directory %s: errno=%d",parts[i],errno);break;}
        pxa_esp_close(fd);fd=next;
    }
    /* A missing receipt never grants ownership of preexisting private data. */
    struct stat st;
    if(status==PXA_STATUS_OK && (pxa_esp_fstatat(fd,"data",&st,AT_SYMLINK_NOFOLLOW)==0 ||
        errno!=ENOENT))status=PXA_STATUS_DENIED;
    pxa_esp_close(fd);return status;
}

pxa_status_t pxa_esp_card_approve(const pxa_esp_card_candidate_t *item,bool consent,pxa_posix_app_home_t *home) {
    pxa_status_t status=pxa_esp_card_home(item->epoch,item->publisher,item->app,home);
    uint64_t previous=0;
    if(status==PXA_STATUS_OK) {
        if(home->record.flags&PXA_INSTALL_RECORD_ARCHIVED)return PXA_STATUS_DENIED;
        if(!memcmp(home->record.manifest_sha256,item->digest,32))return PXA_STATUS_OK;
        if(!consent || item->sequence<=home->record.release_sequence)return PXA_STATUS_DENIED;
        previous=home->record.generation;
        if(previous==UINT64_MAX)return PXA_STATUS_LIMIT_EXCEEDED;
    } else if(status==PXA_STATUS_NOT_FOUND && (consent || item->preload)) {
        pxa_volume_info_t info;
        status=control_path(item->epoch,item->publisher,item->app,home,&info);
        if(status==PXA_STATUS_OK)status=create_control(home->home,item->epoch);
        if(status!=PXA_STATUS_OK)return status;
        home->record.app_volume=info.id;
        home->record.flags=PXA_INSTALL_RECORD_ENABLED;
        home->record.data_generation=1;
        esp_fill_random(home->record.install_id,sizeof(home->record.install_id));
        memcpy(home->record.publisher_root,item->publisher,32);
        strcpy(home->record.app_id,item->app);
    } else return status;
    memcpy(home->record.manifest_sha256,item->digest,32);
    home->record.release_sequence=item->sequence;
    home->record.generation=previous+1;
    return pxa_esp_card_commit(home,previous);
}

#include "pxa_esp_card_apps.h"
#include "pxa_esp_record_seal.h"
#include "pxa_esp_volumes.h"
#include "pxa_esp_ui_shell.h"
#include "pxa/pxa_debug_install.h"
#include "pxa_esp_host.h"
#include "pxa/esp/pxa_esp_posix_shim.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static const char *TAG="PxaCardApps";
static pthread_mutex_t scan_lock=PTHREAD_MUTEX_INITIALIZER;
static bool bootstrapped;
static uint64_t scans[PXA_ESP_STORAGE_MAX_VOLUMES];
static const int directory_flags=O_RDONLY|O_CLOEXEC|O_DIRECTORY|O_NOFOLLOW;

typedef enum { SKIP, APPROVED, NEEDS_CONSENT } card_action_t;

typedef struct card_item {
    pxa_esp_card_candidate_t app;
    struct card_item *next;
    card_action_t action;
    bool duplicate;
} card_item_t;
typedef struct {
    uint64_t epoch;
    card_item_t *items;
    size_t count;
    bool limit_reported;
    unsigned restored,failed;
    char *failures;
    size_t failure_bytes;
    pxa_esp_card_progress_t *progress;
} card_scan_t;

static bool component(const char *s) {
    size_t n=strlen(s);
    if(!n || n>64 || s[0]=='.' || s[0]=='-')return false;
    return strspn(s,"abcdefghijklmnopqrstuvwxyz0123456789_.-")==n;
}
static pxa_status_t installation_tag(void *ctx,pxa_bytes_t purpose,pxa_bytes_t binding,
    pxa_bytes_t body,uint8_t tag[32]) {
    (void)ctx;return pxa_esp_record_seal(purpose,binding,body,tag);
}
static bool transient(pxa_status_t status) {
    return status==PXA_STATUS_IO_ERROR || status==PXA_STATUS_BUSY ||
           status==PXA_STATUS_RESOURCE_LIMIT || status==PXA_STATUS_UNAVAILABLE ||
           status==PXA_STATUS_TIMED_OUT;
}

/* A factory card may contain only the signed package, with no device receipt.
 * Do not inspect or mount a stranger's private filesystem to infer emptiness. */
static bool program_only(int dir) {
    DIR *entries=pxa_esp_opendirat(dir,".");
    if(!entries)return false;
    bool package=false,data=false,clean=true;
    for(;;) {
        errno=0;
        struct dirent *entry=readdir(entries);
        if(!entry) {if(errno)clean=false;break;}
        const char *name=entry->d_name;
        if(!strcmp(name,".") || !strcmp(name,".."))continue;
        if(!strcmp(name,"package"))package=true;
        else if(!strcmp(name,"data"))data=true;
        else if(strcmp(name,"install.0.pxi") && strcmp(name,"install.1.pxi")) {clean=false;break;}
    }
    if(closedir(entries)!=0 || !clean || !package)return false;
    if(!data)return true;
    struct stat st;
    if(pxa_esp_fstatat(dir,"data",&st,AT_SYMLINK_NOFOLLOW)!=0 || !S_ISDIR(st.st_mode))return false;
    entries=pxa_esp_opendirat(dir,"data");
    if(!entries)return false;
    for(;;) {
        errno=0;
        struct dirent *entry=readdir(entries);
        if(!entry) {if(errno)clean=false;break;}
        if(strcmp(entry->d_name,".") && strcmp(entry->d_name,"..")) {clean=false;break;}
    }
    return closedir(entries)==0 && clean;
}

/* A locally authenticated installation (including a disabled or archived one)
 * belongs to the normal catalog. Never adopt an unfinished transaction. */
static pxa_status_t foreign_home(const char *path,const pxa_volume_id_t *volume,pxa_esp_card_candidate_t *item) {
    item->preload=false;
    int dir=pxa_esp_open(path,directory_flags);
    if(dir<0)return errno==ENOENT?PXA_STATUS_NOT_FOUND:PXA_STATUS_IO_ERROR;
    char locator[PXA_POSIX_APP_LOCATOR_BYTES];
    struct stat st;
    pxa_status_t status=pxa_esp_installations_locator(item->publisher,item->app,locator,sizeof(locator));
    static const char *const pending[]={"install.pending.pxi",".transfer.0.pxm",".transfer.1.pxm",
        ".transfer.0.pxm.pending",".transfer.1.pxm.pending"};
    for(size_t i=0;status==PXA_STATUS_OK && i<sizeof(pending)/sizeof(pending[0]);++i) {
        if(pxa_esp_fstatat(dir,pending[i],&st,AT_SYMLINK_NOFOLLOW)==0)status=PXA_STATUS_BAD_STATE;
        else if(errno!=ENOENT)status=PXA_STATUS_IO_ERROR;
    }
    if(status==PXA_STATUS_OK) {
        pxa_posix_install_record_auth_t auth={.binding={(uint8_t *)locator,strlen(locator)},.make_tag=installation_tag};
        pxa_install_record_t record;
        status=pxa_posix_install_record_load_with_auth(dir,volume,&auth,&record);
        if(status==PXA_STATUS_OK)status=PXA_STATUS_BAD_STATE;
        else if(status==PXA_STATUS_DENIED || status==PXA_STATUS_NOT_FOUND) {
            item->preload=program_only(dir);
            if(item->preload || status==PXA_STATUS_DENIED)status=PXA_STATUS_OK;
        }
    }
    if(pxa_esp_close(dir)!=0 && status==PXA_STATUS_OK)status=PXA_STATUS_IO_ERROR;
    return status;
}

static void failure(card_scan_t *,const char *,pxa_status_t,bool);

static pxa_status_t collect(card_scan_t *scan,const char *parent,const char *app,const pxa_volume_id_t *volume) {
    char path[PXA_ESP_PACKAGE_ROOT_BYTES];
    if(!component(app) || snprintf(path,sizeof(path),"%s/%s",parent,app)>=(int)sizeof(path))return PXA_STATUS_OK;
    pxa_esp_card_candidate_t item={.epoch=scan->epoch};
    strcpy(item.app,app);
    pxa_status_t status;
    for(unsigned attempt=0;;++attempt) {
        /* Inspection may select a signed CPU-specific variant in item.source. */
        if(snprintf(item.source,sizeof(item.source),"%s/package",path)>=(int)sizeof(item.source))return PXA_STATUS_OK;
        status=pxa_esp_card_inspect(&item);
        if(status==PXA_STATUS_OK)status=foreign_home(path,volume,&item);
        if(!transient(status) || attempt==2)break;
        vTaskDelay(pdMS_TO_TICKS(200u*(attempt+1)));
    }
    if(status!=PXA_STATUS_OK) {
        if(transient(status))failure(scan,app,status,false);
        return PXA_STATUS_OK;
    }
    for(card_item_t *other=scan->items;other;other=other->next)
        if(!strcmp(other->app.app,app) && !memcmp(other->app.publisher,item.publisher,32)) {
            other->duplicate=true;return PXA_STATUS_OK;
        }
    if(scan->count>=128) {
        if(!scan->limit_reported)failure(scan,app,PXA_STATUS_LIMIT_EXCEEDED,false);
        scan->limit_reported=true;
        return PXA_STATUS_OK;
    }
    card_item_t *node=heap_caps_calloc(1,sizeof(*node),MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
    if(!node)return PXA_STATUS_RESOURCE_LIMIT;
    node->app=item;node->next=scan->items;scan->items=node;++scan->count;
    return PXA_STATUS_OK;
}

static pxa_status_t enumerate(card_scan_t *scan,const pxa_volume_id_t *volume) {
    char mount[PXA_ESP_STORAGE_PATH_BYTES],root[PXA_ESP_PACKAGE_ROOT_BYTES];
    if(pxa_esp_storage_volume_path(scan->epoch,mount,sizeof(mount))!=PXA_STATUS_OK)return PXA_STATUS_UNAVAILABLE;
    if(snprintf(root,sizeof(root),"%s/PXA/apps",mount)>=(int)sizeof(root))return PXA_STATUS_LIMIT_EXCEEDED;
    DIR *publishers=opendir(root);
    if(!publishers)return errno==ENOENT?PXA_STATUS_OK:PXA_STATUS_IO_ERROR;
    pxa_status_t status=PXA_STATUS_OK;
    while(status==PXA_STATUS_OK) {
        errno=0;struct dirent *pub=readdir(publishers);
        if(!pub) {if(errno)status=PXA_STATUS_IO_ERROR;break;}
        char parent[PXA_ESP_PACKAGE_ROOT_BYTES];
        if(!component(pub->d_name) || snprintf(parent,sizeof(parent),"%s/%s",root,pub->d_name)>=(int)sizeof(parent))continue;
        DIR *apps=opendir(parent);
        if(!apps) {if(errno!=ENOTDIR && errno!=ENOENT)status=PXA_STATUS_IO_ERROR;continue;}
        while(status==PXA_STATUS_OK) {
            errno=0;struct dirent *app=readdir(apps);
            if(!app) {if(errno)status=PXA_STATUS_IO_ERROR;break;}
            status=collect(scan,parent,app->d_name,volume);
        }
        if(closedir(apps)!=0 && status==PXA_STATUS_OK)status=PXA_STATUS_IO_ERROR;
    }
    if(closedir(publishers)!=0 && status==PXA_STATUS_OK)status=PXA_STATUS_IO_ERROR;
    return status;
}

static void clear_items(card_scan_t *scan) {
    while(scan->items) {
        card_item_t *next=scan->items->next;
        free(scan->items);scan->items=next;
    }
    scan->count=0;
}

static void failure(card_scan_t *scan,const char *name,pxa_status_t status,bool record) {
    const bool zh=pxa_esp_host_locale_is_chinese();
    const char *reason;
    switch(status) {
    case PXA_STATUS_NOT_FOUND: reason=zh?"文件不存在":"File missing";break;
    case PXA_STATUS_UNAVAILABLE: reason=zh?"SD 卡不可用":"SD card unavailable";break;
    case PXA_STATUS_IO_ERROR: reason=zh?"SD 卡读写失败":"SD card read/write failed";break;
    case PXA_STATUS_QUOTA_EXCEEDED: reason=zh?"存储空间不足":"Not enough storage";break;
    case PXA_STATUS_RESOURCE_LIMIT: reason=zh?"内存不足":"Not enough memory";break;
    case PXA_STATUS_DENIED: reason=zh?"校验未通过":"Verification failed";break;
    case PXA_STATUS_BUSY: reason=zh?"应用正在使用":"App is busy";break;
    case PXA_STATUS_UNSUPPORTED: reason=zh?"此设备不支持":"Unsupported on this device";break;
    case PXA_STATUS_LIMIT_EXCEEDED: reason=zh?"超过恢复限制":"Restore limit exceeded";break;
    default: reason=zh?"恢复失败":"Restore failed";break;
    }
    if(record && status==PXA_STATUS_IO_ERROR)
        reason=zh?"无法写入恢复记录":"Cannot write restore record";
    char line[PXA_ESP_PACKAGE_NAME_BYTES+128];
    int length=snprintf(line,sizeof(line),"%s%s · %s (%ld)",scan->failure_bytes?"\n":"",name,reason,(long)status);
    if(length>0 && (size_t)length<sizeof(line)) {
        size_t capacity=scan->failure_bytes+(size_t)length+1;
        char *list=realloc(scan->failures,capacity);
        if(list) {
            memcpy(list+scan->failure_bytes,line,(size_t)length+1);
            scan->failures=list;scan->failure_bytes=capacity-1;
        }
    }
    ++scan->failed;
    ESP_LOGW(TAG,"Restore %s: %ld",name,(long)status);
}

static void respond(void *task,bool approve) {
    xTaskNotify(task,approve?(pxa_card_restore_input_begin()?1u:3u):2u,eSetValueWithOverwrite);
}
static int request_consent(card_scan_t *scan,size_t pending) {
    size_t capacity=pending*(PXA_ESP_PACKAGE_NAME_BYTES+65+16)+1,used=0;
    char *list=heap_caps_malloc(capacity,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
    if(!list)return -1;
    for(card_item_t *node=scan->items;node;node=node->next)if(node->action==NEEDS_CONSENT)
        used+=(size_t)snprintf(list+used,capacity-used,"%s%s (%s, %02x%02x%02x%02x)",used?"\n":"",
            node->app.name,node->app.app,node->app.publisher[0],node->app.publisher[1],
            node->app.publisher[2],node->app.publisher[3]);
    bool shown=pxa_esp_ui_card_prompt(scan->epoch,list,respond,xTaskGetCurrentTaskHandle());
    free(list);
    if(!shown)return -1;
    uint32_t choice=0;
    xTaskNotifyWait(0,UINT32_MAX,&choice,portMAX_DELAY);
    return choice==3?-2:choice==1;
}

static void apply(card_scan_t *scan,card_action_t action,unsigned total) {
    if(!total)return;
    const bool zh=pxa_esp_host_locale_is_chinese();
    const char *stage=action==NEEDS_CONSENT?(zh?"正在校验并恢复":"Verifying and restoring"):(zh?"正在恢复应用":"Restoring apps");
    unsigned done=0;
#if !defined(PXA_LAUNCHER_CACHE)
    const unsigned before=scan->restored;
#endif
    pxa_status_t retained=pxa_esp_volumes_retain(scan->epoch);
    for(card_item_t *node=scan->items;node;node=node->next) {
        if(node->action!=action)continue;
        if(scan->progress)pxa_esp_ui_card_progress_update(scan->progress,stage,node->app.name,done,total);
        pxa_status_t status=retained;
        bool record_failure=false;
        if(retained==PXA_STATUS_OK) {
            for(unsigned attempt=0;attempt<3;++attempt) {
                status=pxa_esp_card_publish(&node->app,action==NEEDS_CONSENT,&record_failure);
                if(record_failure || !transient(status) || attempt==2)break;
                vTaskDelay(pdMS_TO_TICKS(200u*(attempt+1)));
            }
        }
        if(status==PXA_STATUS_OK) {
            ++scan->restored;
            if(action==NEEDS_CONSENT)pxa_host_notify_catalog_changed();
        }
        else failure(scan,node->app.name,status,record_failure);
        ++done;
        vTaskDelay(1);
    }
    if(retained==PXA_STATUS_OK)pxa_esp_volumes_release(scan->epoch);
    /* Rebuild the launcher once per automatic batch. Explicit restores stay progressive. */
#if !defined(PXA_LAUNCHER_CACHE)
    if(action==APPROVED && scan->restored!=before)pxa_host_notify_catalog_changed();
#endif
    if(scan->progress)pxa_esp_ui_card_progress_update(scan->progress,stage,NULL,done,total);
}

static card_action_t binding_action(pxa_esp_card_candidate_t *item,pxa_status_t lookup,
                                    const pxa_install_record_t *record) {
    if(lookup==PXA_STATUS_NOT_FOUND)return item->preload?APPROVED:NEEDS_CONSENT;
    item->preload=false;
    if(lookup!=PXA_STATUS_OK || (record->flags&PXA_INSTALL_RECORD_ARCHIVED))return SKIP;
    if(!memcmp(record->manifest_sha256,item->digest,32))return APPROVED;
    return item->sequence>record->release_sequence?NEEDS_CONSENT:SKIP;
}

static void forget_scan(uint64_t epoch) {
    pthread_mutex_lock(&scan_lock);
    for(size_t i=0;i<PXA_ESP_STORAGE_MAX_VOLUMES;++i)if(scans[i]==epoch)scans[i]=0;
    pthread_mutex_unlock(&scan_lock);
}

static void scan_task(void *arg) {
    card_scan_t *scan=arg;
    pxa_volume_info_t volume;
    unsigned approved=0,pending=0;
    const bool zh=pxa_esp_host_locale_is_chinese();
    pxa_status_t status=pxa_esp_volumes_retain(scan->epoch);
    if(status==PXA_STATUS_OK) {
        for(unsigned attempt=0;attempt<3;++attempt) {
            status=pxa_esp_card_catalog_attach(scan->epoch);
            if(status==PXA_STATUS_NOT_FOUND)status=PXA_STATUS_OK;
            if(status==PXA_STATUS_OK)status=pxa_esp_storage_volume(scan->epoch,&volume);
            if(status==PXA_STATUS_OK)status=enumerate(scan,&volume.id);
            if(!transient(status) || attempt==2)break;
            clear_items(scan);
            vTaskDelay(pdMS_TO_TICKS(200u*(attempt+1)));
        }
        if(status==PXA_STATUS_OK)for(card_item_t *node=scan->items;node;node=node->next) {
            if(node->duplicate)continue;
            pxa_posix_app_home_t home;
            pxa_status_t lookup=pxa_esp_card_home(scan->epoch,node->app.publisher,node->app.app,&home);
            if(lookup!=PXA_STATUS_OK && lookup!=PXA_STATUS_NOT_FOUND) {failure(scan,node->app.name,lookup,false);continue;}
            node->action=binding_action(&node->app,lookup,&home.record);
            if(node->action==APPROVED)++approved;
            if(node->action==NEEDS_CONSENT)++pending;
        }
        pxa_esp_volumes_release(scan->epoch);
    }
    if(status!=PXA_STATUS_OK)failure(scan,zh?"扫描 SD 卡":"SD card scan",status,false);
    ESP_LOGI(TAG,"Card scan: approved=%u candidates=%u status=%ld",approved,pending,(long)status);
    apply(scan,APPROVED,approved);
#if defined(PXA_LAUNCHER_CACHE)
    /* Also retire stale previews for an empty card or an unsuccessful scan. */
    pxa_host_launcher_scan_finished(scan->epoch, status == PXA_STATUS_OK && !scan->failed);
    pxa_host_notify_catalog_changed();
#endif
    int consent=0;
    if(pending) {
        consent=request_consent(scan,pending);
        // The explicit result describes only the applications the user approved.
        if(consent>0)scan->restored=0;
        if(consent!=0)scan->progress=pxa_esp_ui_card_progress_begin(scan->epoch);
        if(consent>0)apply(scan,NEEDS_CONSENT,pending);
        if(consent<0)failure(scan,zh?"恢复确认":"Restore confirmation",
            consent==-2?PXA_STATUS_BUSY:pxa_esp_storage_volume(scan->epoch,&volume)==PXA_STATUS_OK?
            PXA_STATUS_RESOURCE_LIMIT:PXA_STATUS_UNAVAILABLE,false);
    }
    char summary[100];
    snprintf(summary,sizeof(summary),zh?"已恢复 %u 个应用，失败 %u 个":"Restored %u apps, %u failed",
             scan->restored,scan->failed);
    if(scan->failed)forget_scan(scan->epoch);
    if(scan->progress || consent>0)
        pxa_esp_ui_card_progress_end(scan->progress,summary,scan->failed?
            (scan->failures?scan->failures:(zh?"恢复失败":"Restore failed")):NULL);
    if(consent>0)pxa_card_restore_input_end();
    free(scan->failures);
    ESP_LOGI(TAG,"Restored=%u failed=%u",scan->restored,scan->failed);
    clear_items(scan);
    free(scan);
    vTaskDeleteWithCaps(NULL);
}
void pxa_esp_card_apps_mounted(uint64_t epoch) {
    if(!__atomic_load_n(&bootstrapped,__ATOMIC_ACQUIRE))return;
    pxa_volume_info_t volume;
    if(pxa_esp_storage_volume(epoch,&volume)!=PXA_STATUS_OK || volume.ambiguous ||
       !(volume.capabilities&PXA_VOLUME_REMOVABLE) || !(volume.capabilities&PXA_VOLUME_INSTALLABLE))return;
    bool failed=false;
    pthread_mutex_lock(&scan_lock);
    size_t slot=0;
    for(size_t i=0;i<PXA_ESP_STORAGE_MAX_VOLUMES;++i)if(scans[i]==epoch)goto done;
    while(slot<PXA_ESP_STORAGE_MAX_VOLUMES && scans[slot])++slot;
    if(slot<PXA_ESP_STORAGE_MAX_VOLUMES) {
        card_scan_t *scan=calloc(1,sizeof(*scan));
        if(scan) {
            scan->epoch=epoch;
            if(xTaskCreateWithCaps(scan_task,"pxa_card_scan",16384,scan,1,NULL,
                MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT)==pdPASS)scans[slot]=epoch;
            else {free(scan);failed=true;}
        } else failed=true;
    } else failed=true;
done:
    pthread_mutex_unlock(&scan_lock);
    if(failed) {
        ESP_LOGW(TAG,"Not enough memory to start SD discovery");
#if defined(PXA_LAUNCHER_CACHE)
        pxa_host_launcher_scan_finished(epoch, false);
        pxa_host_notify_catalog_changed();
#endif
    }
}
/* Reading signed manifests needs more stack than an unmount caller guarantees. */
static void recheck_task(void *arg) {
    (void)arg;
    pxa_esp_card_catalog_recheck();
    vTaskDeleteWithCaps(NULL);
}
void pxa_esp_card_apps_unmounted(uint64_t epoch) {
    if(!__atomic_load_n(&bootstrapped,__ATOMIC_ACQUIRE))return;
    forget_scan(epoch);
    pxa_esp_ui_card_dismiss(epoch);
    if(pxa_esp_card_catalog_detach(epoch) &&
       xTaskCreateWithCaps(recheck_task,"pxa_card_check",16384,NULL,1,NULL,
           MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT)!=pdPASS)
        ESP_LOGW(TAG,"Not enough memory to recheck duplicate installations");
}
void pxa_esp_card_apps_start(void) {
    __atomic_store_n(&bootstrapped,true,__ATOMIC_RELEASE);
    pxa_volume_info_t volumes[PXA_ESP_STORAGE_MAX_VOLUMES];
    size_t count=pxa_esp_storage_volumes(volumes,PXA_ESP_STORAGE_MAX_VOLUMES);
    for(size_t i=0;i<count && i<PXA_ESP_STORAGE_MAX_VOLUMES;++i)pxa_esp_card_apps_mounted(volumes[i].mount_epoch);
}

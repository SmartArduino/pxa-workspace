#define _GNU_SOURCE
#include "pxa_test_platform.h"
#include <assert.h>
#include <unistd.h>

enum { eSetValueWithOverwrite };
int xTaskNotify(TaskHandle_t,uint32_t,int);
int xTaskNotifyWait(uint32_t,uint32_t,uint32_t *,TickType_t);
#include "../src/package/pxa_esp_card_apps.c"
#include "record_test_auth.h"

static unsigned published,notified,progress_count;
static const char *expected[]={"first","broken","third","third","readonly"};
static const unsigned notifications_before[]={0,1,1,1,2};

static record_test_auth_context_t key={{1},1};
pxa_status_t pxa_esp_record_seal(pxa_bytes_t domain,pxa_bytes_t binding,pxa_bytes_t body,uint8_t tag[32]) {
    return record_test_tag(&key,domain,binding,body,tag);
}

void *heap_caps_malloc(size_t bytes,unsigned caps) {(void)caps;return malloc(bytes);}
void heap_caps_free(void *memory) {free(memory);}
void test_log(const char *tag,const char *message,...) {(void)tag;(void)message;}
void vTaskDelay(TickType_t ticks) {(void)ticks;}
bool pxa_esp_host_locale_is_chinese(void) {return false;}
pxa_status_t pxa_esp_volumes_retain(uint64_t epoch) {assert(epoch==9);return PXA_STATUS_OK;}
pxa_status_t pxa_esp_volumes_release(uint64_t epoch) {assert(epoch==9);return PXA_STATUS_OK;}
void pxa_host_notify_catalog_changed(void) {++notified;}

pxa_status_t pxa_esp_card_publish(const pxa_esp_card_candidate_t *item,bool consent,bool *record_failure) {
    if(item->preload) {
        assert(!consent && !strcmp(item->name,"preloaded"));
        return PXA_STATUS_OK;
    }
    assert(consent && published<sizeof(expected)/sizeof(expected[0]));
    assert(notified==notifications_before[published]);
    assert(!strcmp(item->name,expected[published]));
    ++published;
    if(published==2)return PXA_STATUS_DENIED;
    if(published==3)return PXA_STATUS_IO_ERROR;
    if(published==5) {*record_failure=true;return PXA_STATUS_IO_ERROR;}
    return PXA_STATUS_OK;
}

void pxa_esp_ui_card_progress_update(pxa_esp_card_progress_t *view,const char *stage,
                                     const char *name,unsigned done,unsigned total) {
    (void)view;
    assert(stage && done==progress_count && total==4);
    assert((name!=NULL)==(done<total));
    ++progress_count;
}

int main(void) {
    assert(!mkdir("factory",0700) && !mkdir("factory/package",0700));
    char *path=realpath("factory",NULL);
    const pxa_volume_id_t volume={{4}};
    card_item_t preload={.app={.name="preloaded",.app="game",.sequence=3,.publisher={1}}};
    assert(path && !foreign_home(path,&volume,&preload.app) && preload.app.preload);
    assert(!mkdir("factory/data",0700));
    assert(!foreign_home(path,&volume,&preload.app) && preload.app.preload);
    assert(!mkdir("factory/data/private.blocks",0700));
    assert(foreign_home(path,&volume,&preload.app)==PXA_STATUS_NOT_FOUND && !preload.app.preload);
    /* A normal installation is owned by its device. With another device key
     * and existing data it must take the explicit restore path. */
    int dir=pxa_esp_open(path,directory_flags);assert(dir>=0);
    char locator[PXA_POSIX_APP_LOCATOR_BYTES];
    assert(!pxa_esp_installations_locator(preload.app.publisher,preload.app.app,locator,sizeof(locator)));
    pxa_posix_install_record_auth_t auth={.binding={(uint8_t *)locator,strlen(locator)},.make_tag=installation_tag};
    pxa_install_record_t local={.app_volume=volume,.generation=1,.data_generation=1,.install_id={42},
        .publisher_root={1},.manifest_sha256={2},.flags=PXA_INSTALL_RECORD_ENABLED,.app_id="game",.release_sequence=3};
    assert(!pxa_posix_install_record_commit_with_auth(dir,0,&local,&auth) && !pxa_esp_close(dir));
    assert(foreign_home(path,&volume,&preload.app)==PXA_STATUS_BAD_STATE && !preload.app.preload);
    key.key[0]=2;
    assert(!foreign_home(path,&volume,&preload.app) && !preload.app.preload);
    assert(!rmdir("factory/data/private.blocks") && !rmdir("factory/data"));
    FILE *pending=fopen("factory/install.pending.pxi","wb");assert(pending && !fclose(pending));
    assert(foreign_home(path,&volume,&preload.app)==PXA_STATUS_BAD_STATE && !preload.app.preload);
    assert(!unlink("factory/install.pending.pxi") && !symlink("package","factory/data"));
    assert(!foreign_home(path,&volume,&preload.app) && !preload.app.preload);
    assert(!unlink("factory/data") && !foreign_home(path,&volume,&preload.app) && preload.app.preload);
    free(path);
    pxa_install_record_t record={.release_sequence=2};
    preload.action=binding_action(&preload.app,PXA_STATUS_NOT_FOUND,NULL);
    assert(preload.action==APPROVED);
    card_scan_t silent={.items=&preload,.epoch=9};
    apply(&silent,APPROVED,1);
    assert(silent.restored==1 && notified==1 && !progress_count);
    notified=0;
    preload.app.digest[0]=1;
    assert(binding_action(&preload.app,PXA_STATUS_OK,&record)==NEEDS_CONSENT && !preload.app.preload);
    assert(binding_action(&preload.app,PXA_STATUS_NOT_FOUND,NULL)==NEEDS_CONSENT);
    record.release_sequence=4;
    assert(binding_action(&preload.app,PXA_STATUS_OK,&record)==SKIP);
    record.manifest_sha256[0]=1;
    assert(binding_action(&preload.app,PXA_STATUS_OK,&record)==APPROVED);
    record.flags=PXA_INSTALL_RECORD_ARCHIVED;
    assert(binding_action(&preload.app,PXA_STATUS_OK,&record)==SKIP);
    card_item_t apps[]={
        {.app={.name="first"},.action=NEEDS_CONSENT},
        {.app={.name="broken"},.action=NEEDS_CONSENT},
        {.app={.name="already approved"},.action=APPROVED},
        {.app={.name="third"},.action=NEEDS_CONSENT},
        {.app={.name="readonly"},.action=NEEDS_CONSENT},
    };
    for(unsigned i=1;i<sizeof(apps)/sizeof(apps[0]);++i)apps[i-1].next=&apps[i];
    card_scan_t scan={.items=apps,.epoch=9,.progress=(pxa_esp_card_progress_t *)&apps};
    apply(&scan,NEEDS_CONSENT,4);
    assert(scan.restored==2 && scan.failed==2 && progress_count==5 && notified==2 && published==5);
    assert(strstr(scan.failures,"broken") && strstr(scan.failures,"readonly"));
    free(scan.failures);
    puts("Card restore: independent results, immediate catalog updates, transient retry and both failure reasons passed");
}

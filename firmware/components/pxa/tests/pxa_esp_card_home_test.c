#define _GNU_SOURCE
#include "pxa_esp_card_apps.h"
#include "pxa_esp_record_seal.h"
#include "pxa/pxa_esp_storage.h"
#include "record_test_auth.h"
#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

static record_test_auth_context_t key={{1},1};
static char mount[128];
static uint64_t epoch=7;
void test_log(const char *tag,const char *message,...) {(void)tag;(void)message;}
void *heap_caps_malloc(size_t bytes,unsigned caps) {(void)caps;return malloc(bytes);}
void heap_caps_free(void *memory) {free(memory);}
pxa_status_t pxa_esp_record_seal(pxa_bytes_t domain,pxa_bytes_t binding,pxa_bytes_t body,uint8_t tag[32]) {
    return record_test_tag(&key,domain,binding,body,tag);
}
pxa_status_t pxa_esp_storage_volume(uint64_t selected,pxa_volume_info_t *info) {
    if(selected!=epoch)return PXA_STATUS_UNAVAILABLE;
    *info=(pxa_volume_info_t){.id={{4}},.capabilities=PXA_VOLUME_REMOVABLE,.state=PXA_VOLUME_READY};
    return PXA_STATUS_OK;
}
pxa_status_t pxa_esp_storage_volume_path(uint64_t selected,char *out,size_t bytes) {
    assert(selected==epoch && strlen(mount)<bytes);
    strcpy(out,mount);return PXA_STATUS_OK;
}
pxa_status_t pxa_esp_storage_refresh_volume(uint64_t selected) {return selected==epoch?PXA_STATUS_OK:PXA_STATUS_UNAVAILABLE;}
void esp_fill_random(void *out,size_t bytes) {memset(out,key.key[0],bytes);}

int main(void) {
    strcpy(mount,"/tmp/pxa-card-XXXXXX");assert(mkdtemp(mount));
    char path[640];snprintf(path,sizeof(path),"%s/PXA",mount);assert(!mkdir(path,0700));
    pxa_esp_card_candidate_t item={.app="game",.publisher={1},.digest={2},.sequence=3,.epoch=7};
    pxa_posix_app_home_t a,b;
    assert(pxa_esp_card_approve(&item,false,&a)==PXA_STATUS_NOT_FOUND);
    snprintf(path,sizeof(path),"%s/PXA/system",mount);assert(access(path,F_OK)<0);
    item.preload=true;
    assert(!pxa_esp_card_approve(&item,false,&a));
    item.preload=false;
    assert(a.record.generation==1 && a.record.data_generation==1);
    assert(!pxa_esp_card_approve(&item,false,&b) && !memcmp(&a.record,&b.record,sizeof(a.record)));
    /* Same physical card and signed app, different board key. */
    key.key[0]=2;
    assert(pxa_esp_card_approve(&item,false,&b)==PXA_STATUS_NOT_FOUND);
    assert(!pxa_esp_card_approve(&item,true,&b));
    assert(strcmp(a.home,b.home) && memcmp(a.record.install_id,b.record.install_id,16));
    ++item.digest[0];
    assert(pxa_esp_card_approve(&item,true,&b)==PXA_STATUS_DENIED);
    ++item.sequence;assert(pxa_esp_card_approve(&item,false,&b)==PXA_STATUS_DENIED);
    assert(!pxa_esp_card_approve(&item,true,&b) && b.record.generation==2);
    ++epoch;assert(pxa_esp_card_approve(&item,true,&b)==PXA_STATUS_UNAVAILABLE);
    item.epoch=epoch;assert(!pxa_esp_card_approve(&item,false,&b));
    /* Merely creating a code slot does not authorize it. A receipt switch
     * keeps the device's install ID and private data generation. */
    assert(!pxa_esp_card_create_code_slot(&b,0));
    assert(!pxa_esp_card_code_path(&b,0,path,sizeof(path)));
    assert(strncmp(path,b.home,strlen(b.home))==0 && access(path,F_OK)<0);
    assert(!mkdir(path,0700));
    pxa_posix_app_home_t current;
    assert(!pxa_esp_card_home(epoch,item.publisher,item.app,&current));
    assert(current.record.generation==2 && !memcmp(current.record.manifest_sha256,item.digest,32));
    ++b.record.generation;
    b.record.release_sequence=++item.sequence;
    b.record.manifest_sha256[0]=++item.digest[0];
    assert(!pxa_esp_card_commit(&b,2));
    assert(!pxa_esp_card_home(epoch,item.publisher,item.app,&current));
    assert(current.record.generation==3 && current.record.data_generation==1 &&
        !memcmp(current.record.install_id,b.record.install_id,16) &&
        !memcmp(current.record.manifest_sha256,item.digest,32));
    assert(!rmdir(path));
    *strrchr(path,'/')=0;assert(!rmdir(path));
    /* Loss of a mirror preserves consent. Loss of both must not adopt data. */
    snprintf(path,sizeof(path),"%s/install.0.pxi",b.home);assert(!unlink(path));
    assert(!pxa_esp_card_approve(&item,false,&b));
    snprintf(path,sizeof(path),"%s/data",b.home);assert(!mkdir(path,0700));
    snprintf(path,sizeof(path),"%s/install.1.pxi",b.home);assert(!unlink(path));
    assert(pxa_esp_card_approve(&item,true,&b)==PXA_STATUS_DENIED);
    snprintf(path,sizeof(path),"%s/data",b.home);assert(!rmdir(path));assert(!rmdir(b.home));
    key.key[0]=1;item.digest[0]-=2;item.sequence-=2;
    assert(!pxa_esp_card_approve(&item,false,&b) && !strcmp(a.home,b.home) && b.record.generation==1);
    for(int slot=0;slot<2;++slot) {
        snprintf(path,sizeof(path),"%s/install.%d.pxi",a.home,slot);
        int fd=open(path,O_RDWR);assert(fd>=0 && pwrite(fd,"x",1,0)==1 && !close(fd));
    }
    assert(pxa_esp_card_approve(&item,true,&a)==PXA_STATUS_DENIED);
    for(int slot=0;slot<2;++slot) {
        snprintf(path,sizeof(path),"%s/install.%d.pxi",a.home,slot);assert(!unlink(path));
    }
    assert(!rmdir(a.home));
    snprintf(path,sizeof(path),"%s/PXA/system/card-apps",mount);assert(!rmdir(path));
    snprintf(path,sizeof(path),"%s/PXA/system",mount);assert(!rmdir(path));
    snprintf(path,sizeof(path),"%s/PXA",mount);assert(!rmdir(path) && !rmdir(mount));
    puts("Card apps: two boards, consent, return to original board, stale mount, rollback, torn and missing records passed");
}

#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "pxa_esp_package_store.h"
#include "pxa/posix/pxa_posix_app_store.h"
#define PXA_ESP_PACKAGE_MAX_ID 65
#define PXA_ESP_PACKAGE_MAX_PATH 160
#define PXA_ESP_PACKAGE_MAX_ASSET_PATH 256
#define PXA_ESP_SIGNED_MANIFEST_MAX_BYTES (128u * 1024u)
#define PXA_ESP_HOST_MAX_PATH 160
typedef struct {char name[128],description[512],icon_path[256];} pxa_host_package_metadata_t;
static struct {int initialized;} g_host={1};
#define ESP_LOGE(...) ((void)0)
typedef struct {
    char id[65],root[160]; uint8_t publisher_key_id[32];
    int installed,enabled,input_method,has_publisher_key_id,ambiguous,card_app,card_verified;
    uint64_t mount_epoch;uint8_t manifest_sha256[32];
} pxa_esp_package_entry_t;
static pxa_esp_package_entry_t entry;
static struct {
    void *metadata_lock,*transaction_lock;
    pxa_package_limits_t limits;
    pxa_posix_installer_t *installer;
    pxa_posix_ime_provider_t *card_ime;
    uint64_t card_ime_epoch;
} store,*g_store=&store;
static int metadata,transaction,allocations,fail_allocation,live,opens,reads,short_read;
static int update_before_transaction;
static void *failed_lock;
static int pins,verified_calls;
static bool payload_ok=true,mounted=true;
static pxa_status_t pxa_esp_volumes_retain(uint64_t epoch) {
    assert(epoch==8);if(!mounted)return PXA_STATUS_UNAVAILABLE;
    ++pins;return PXA_STATUS_OK;
}
static void pxa_esp_volumes_release(uint64_t epoch) {assert(epoch==8 && pins==1);--pins;}
static bool verify_card_launch(const char *id,const char *root,const char *app,uint64_t epoch,const uint8_t digest[32]) {
    assert(!strcmp(id,"test") && !strcmp(root,entry.root) && !strcmp(app,entry.id) && epoch==8 && pins);
    assert(!memcmp(digest,entry.manifest_sha256,32));++verified_calls;
    entry.card_verified=payload_ok;return payload_ok;
}
/* The fixture supplies the hash outcome separately from payload admission. */
static pxa_status_t pxa_esp_mbedtls_sha256(const uint8_t *data,size_t bytes,uint8_t digest[32]) {
    assert(data && bytes);memset(digest,7,32);return PXA_STATUS_OK;
}
static bool store_is_initialized(void) {return true;}
static bool take_lock(void *lock) {
    int *held=lock;assert(!*held);
    if(lock==failed_lock)return false;
    if(lock==store.transaction_lock && update_before_transaction) {
        /* An update can finish while the loader waits for its transaction
         * lease. The catalog then points at the new generation only. */
        assert(!metadata);assert(rename("package","package-next")==0);
        strcpy(entry.root,"package-next");update_before_transaction=0;
    }
    *held=1;return true;
}
static void release_lock(void *lock) {int *held=lock;assert(*held);*held=0;}
#define pdTRUE 1
#define xSemaphoreTake(lock,delay) take_lock(lock)
static pxa_status_t card_entry_home(const pxa_esp_package_entry_t *app,pxa_posix_app_home_t *home) {
    assert(app==&entry && metadata);
    home->record.flags=PXA_INSTALL_RECORD_ENABLED;
    return PXA_STATUS_OK;
}
static struct pxa_posix_ime_provider {const pxa_package_manifest_t *manifest;} ime;
pxa_status_t pxa_posix_ime_provider_open_begin(pxa_posix_installer_t *installer,const char *root,
    pxa_runtime_t *runtime,const pxa_component_engine_t *engine,const pxa_package_activation_profile_t *services,
    const pxa_package_host_profile_t *host,pxa_posix_ime_provider_t **out) {
    (void)installer;(void)runtime;(void)engine;(void)services;(void)host;
    assert(transaction && !metadata && pins && !strcmp(root,entry.root));
    *out=&ime;return PXA_STATUS_OK;
}
const pxa_package_manifest_t *pxa_posix_ime_provider_manifest(const pxa_posix_ime_provider_t *p) {return p->manifest;}
bool pxa_posix_ime_provider_loading(const pxa_posix_ime_provider_t *p) {return p==&ime;}
void pxa_posix_ime_provider_close(pxa_posix_ime_provider_t *p) {assert(p==&ime);}
static pxa_esp_package_entry_t *find_entry(const char *id) {return !strcmp(id,"test")?&entry:NULL;}
static void *esp_alloc(size_t n) {
    if (++allocations==fail_allocation)return NULL;
    void *p=malloc(n);if(p)++live;return p;
}
static void release_buffer(void *p) {if(p) {assert(live>0);--live;}free(p);}
static FILE *open_manifest(const char *path,const char *mode) {
    assert(transaction);if(!strcmp(mode,"rb"))++opens;return fopen(path,mode);
}
static size_t read_manifest(void *p,size_t s,size_t n,FILE *f) {
    ++reads;size_t got=fread(p,s,n,f);return short_read && got?got-1:got;
}
#define fopen open_manifest
#define fread read_manifest
#define free release_buffer
// PRODUCTION
#undef fopen
#undef fread
#undef free
static void discard(pxa_posix_installer_result_t *r) {
    release_buffer(r->manifest_workspace);release_buffer(r->encoded);
    r->manifest_workspace=NULL;r->encoded=NULL;*r->manifest=NULL;
}
static void rejected(pxa_posix_installer_result_t *r) {
    assert(!pxa_esp_package_store_prepare_launch("test",r));
    assert(!*r->manifest && !r->manifest_workspace && !r->encoded && !live);
    assert(!metadata && !transaction);
}
int main(void) {
    store.metadata_lock=&metadata;store.transaction_lock=&transaction;
    pxa_package_limits_init(&store.limits);
    strcpy(entry.root,"package");strcpy(entry.id,"launch-fixture");
    entry.installed=entry.has_publisher_key_id=1;
    FILE *pub=fopen("publisher.bin","rb");assert(pub);
    assert(fread(entry.publisher_key_id,1,32,pub)==32);fclose(pub);
    char root[160];pxa_package_manifest_t *manifest=NULL;
    pxa_posix_installer_result_t r={.struct_size=sizeof(r),.root=root,.root_capacity=sizeof(root),.manifest=&manifest};
    for(int i=0;i<3;++i) {
        opens=reads=allocations=0;
        assert(pxa_esp_package_store_prepare_launch("test",&r));
        assert(opens==1 && reads==1 && live==2 && manifest && !strcmp(root,entry.root));
        assert(manifest->app_id.size==strlen(entry.id));
        pxa_package_manifest_t original=*manifest,variant=*manifest;
        original.has_release_sequence=variant.has_release_sequence=1;
        original.release_sequence=variant.release_sequence=2;
        assert(card_variant_allowed(&original,&variant,false));
        assert(!card_variant_allowed(&original,&variant,true));
        variant.version=(pxa_bytes_t){(const uint8_t *)"other",5};
        assert(!card_variant_allowed(&original,&variant,false));
        variant.release_sequence=3;
        assert(card_variant_allowed(&original,&variant,true));
        variant.release_sequence=1;
        assert(!card_variant_allowed(&original,&variant,false));
        variant.release_sequence=3;variant.publisher_key_id=(const uint8_t[32]){0};
        assert(!card_variant_allowed(&original,&variant,true));
        discard(&r);assert(!live);
    }
    update_before_transaction=1;
    assert(pxa_esp_package_store_prepare_launch("test",&r));
    assert(!strcmp(root,"package-next"));discard(&r);
    assert(rename("package-next","package")==0);strcpy(entry.root,"package");
    failed_lock=store.transaction_lock;rejected(&r);
    failed_lock=store.metadata_lock;rejected(&r);failed_lock=NULL;
    for(int fail=1;fail<=2;++fail) {allocations=0;fail_allocation=fail;rejected(&r);}
    fail_allocation=0;
    strcpy(entry.id,"wrong-app");rejected(&r);strcpy(entry.id,"launch-fixture");
    entry.publisher_key_id[0]^=1;rejected(&r);entry.publisher_key_id[0]^=1;
    short_read=1;rejected(&r);short_read=0;
    entry.ambiguous=1;opens=reads=0;rejected(&r);assert(!opens && !reads);entry.ambiguous=0;
    /* Desktop localization shares the current-generation snapshot loader:
     * one manifest read per app, with ownership released on all failures. */
    pxa_host_package_metadata_t localized;
    opens=reads=0;
    assert(pxa_esp_host_resolve_package_metadata("test","zh-CN",&localized));
    assert(opens==1 && reads==1 && localized.name[0] && !live);
    for(int fail=1;fail<=2;++fail) {
        allocations=0;fail_allocation=fail;
        assert(!pxa_esp_host_resolve_package_metadata("test","zh-CN",&localized));
        assert(!live && !metadata && !transaction);
    }
    fail_allocation=0;entry.ambiguous=1;opens=reads=0;
    assert(!pxa_esp_host_resolve_package_metadata("test","zh-CN",&localized));
    assert(!opens && !reads && !live);entry.ambiguous=0;
    entry.card_app=1;entry.mount_epoch=8;memset(entry.manifest_sha256,7,32);
    assert(pxa_esp_host_resolve_package_metadata("test","zh-CN",&localized));
    assert(!verified_calls && !pins);
    payload_ok=false;
#if CONFIG_PXA_VERIFY_SD_APP_ON_LAUNCH
    rejected(&r);assert(verified_calls==1 && !pins);
#else
    assert(pxa_esp_package_store_prepare_launch("test",&r));discard(&r);
    assert(!verified_calls && !entry.card_verified && !pins);
#endif
    payload_ok=true;assert(pxa_esp_package_store_prepare_launch("test",&r));discard(&r);
    assert(pxa_esp_package_store_prepare_launch("test",&r));discard(&r);
#if CONFIG_PXA_VERIFY_SD_APP_ON_LAUNCH
    assert(verified_calls==2 && !pins);
#else
    assert(!verified_calls && !entry.card_verified && !pins);
#endif
    ++entry.manifest_sha256[0];rejected(&r);assert(!pins);--entry.manifest_sha256[0];
    /* A restored input method must follow the same launch policy. */
    entry.enabled=entry.input_method=1;entry.card_verified=verified_calls=0;
    assert(pxa_esp_package_store_prepare_metadata("test",&r));ime.manifest=manifest;
    assert(!verified_calls && !pins);
    pxa_posix_ime_provider_t *provider=NULL;
    payload_ok=false;
#if CONFIG_PXA_VERIFY_SD_APP_ON_LAUNCH
    assert(pxa_esp_package_store_begin_ime("test",NULL,NULL,NULL,NULL,&provider)==PXA_STATUS_DENIED);
    assert(!provider && !transaction && !pins && verified_calls==1);
    payload_ok=true;
#endif
    for(int i=0;i<2;i++) {
        assert(pxa_esp_package_store_begin_ime("test",NULL,NULL,NULL,NULL,&provider)==PXA_STATUS_OK);
        assert(provider==&ime && pins==1 && transaction);
        pxa_esp_package_store_close_ime(provider);
        assert(!store.card_ime && !pins && !transaction);
    }
#if CONFIG_PXA_VERIFY_SD_APP_ON_LAUNCH
    assert(verified_calls==2 && entry.card_verified);
#else
    assert(!verified_calls && !entry.card_verified);
#endif
    ++entry.manifest_sha256[0];
    assert(pxa_esp_package_store_begin_ime("test",NULL,NULL,NULL,NULL,&provider)==PXA_STATUS_DENIED);
    assert(!provider && !transaction && !pins);--entry.manifest_sha256[0];
    discard(&r);
    mounted=false;rejected(&r);assert(!pins);entry.card_app=0;
    r.root_capacity=1;rejected(&r);r.root_capacity=sizeof(root);
    FILE *file=fopen("package/manifest.pxm","r+b");assert(file);
    int first=fgetc(file);rewind(file);fputc(first^255,file);fclose(file);rejected(&r);
    file=fopen("package/manifest.pxm","r+b");assert(file);fputc(first,file);fclose(file);
    assert(pxa_esp_package_store_prepare_launch("test",&r));discard(&r);
    assert(truncate("package/manifest.pxm",PXA_ESP_SIGNED_MANIFEST_MAX_BYTES+1)==0);
    opens=reads=allocations=0;rejected(&r);
    assert(opens==1 && !reads && !allocations);
    assert(truncate("package/manifest.pxm",0)==0);rejected(&r);
    assert(unlink("package/manifest.pxm")==0);rejected(&r);
    puts("PASS: current launch generation, lock ordering, one-read manifest and failure cleanup");
}

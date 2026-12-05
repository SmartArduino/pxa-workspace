#define _GNU_SOURCE
#include "pxa_esp_fs_roots.h"
#include "pxa_esp_ui_shell.h"
#include "pxa_esp_record_seal.h"
#include "pxa/pxa_esp_storage.h"
#include "esp_vfs_fat.h"
#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <openssl/hmac.h>
#include "../src/services/pxa_esp_fs_roots.c"

/* Namespace MAC and grant MAC are independent Host authorities. */
pxa_status_t pxa_esp_record_seal(pxa_bytes_t purpose,pxa_bytes_t binding,pxa_bytes_t body,uint8_t tag[32]) {
    uint8_t input[512]={0},key[32]={0x67};size_t size=12;unsigned tag_bytes=0;
    assert(12+purpose.size+binding.size+body.size<=sizeof(input));
    pxa_write_u32(input,(uint32_t)purpose.size);pxa_write_u32(input+4,(uint32_t)binding.size);pxa_write_u32(input+8,(uint32_t)body.size);
    memcpy(input+size,purpose.data,purpose.size);size+=purpose.size;
    memcpy(input+size,binding.data,binding.size);size+=binding.size;
    memcpy(input+size,body.data,body.size);size+=body.size;
    assert(HMAC(EVP_sha256(),key,sizeof(key),input,size,tag,&tag_bytes) && tag_bytes==32);
    return PXA_STATUS_OK;
}
static unsigned random_state=1,allocation_count,fat_space_queries;
static void *allocations[8];
struct pxa_esp_app_storage {const char *root;uint8_t key[32];uint64_t media_epoch;};
uint64_t pxa_esp_app_storage_media_epoch(const pxa_esp_app_storage_t *storage) {return storage?storage->media_epoch:0;}
pxa_status_t pxa_esp_app_storage_root(pxa_esp_app_storage_t *storage,const char **root) {
    assert(storage);*root=storage->root;return PXA_STATUS_OK;
}
pxa_status_t pxa_esp_app_storage_seal_grants(pxa_esp_app_storage_t *storage,pxa_bytes_t body,uint8_t tag[32]) {
    unsigned size=0;
    assert(HMAC(EVP_sha256(),storage->key,32,body.data,body.size,tag,&size) && size==32);return PXA_STATUS_OK;
}
pxa_status_t pxa_esp_app_storage_verify_grants(pxa_esp_app_storage_t *storage,pxa_bytes_t body,const uint8_t tag[32]) {
    uint8_t expected[32];assert(!pxa_esp_app_storage_seal_grants(storage,body,expected));
    return memcmp(expected,tag,32)?PXA_STATUS_DENIED:PXA_STATUS_OK;
}
void *heap_caps_malloc(size_t bytes,unsigned caps) {(void)caps;return malloc(bytes);}
void *heap_caps_calloc(size_t n,size_t bytes,unsigned caps) {(void)caps;return calloc(n,bytes);}
void heap_caps_free(void *memory) {free(memory);}
uint32_t esp_random(void) {random_state=random_state*1664525u+1013904223u;return random_state;}
void esp_fill_random(void *output,size_t bytes) {
    uint8_t *p=output;for(size_t i=0;i<bytes;++i)p[i]=(uint8_t)esp_random();
}
esp_err_t esp_vfs_fat_info(const char *path,uint64_t *total,uint64_t *free_bytes) {
    (void)path;++fat_space_queries;*total=4000000;*free_bytes=3000000;return ESP_OK;
}
void test_log(const char *tag,const char *format,...) {(void)tag;(void)format;}
static uint32_t back_prompt,posted_prompt,dismissed_prompt;
static unsigned modals;
int pxa_esp_ui_shell_post_directory_prompt(const pxa_esp_ui_directory_prompt_t *p) {posted_prompt=p->prompt_id;return 1;}
void pxa_esp_ui_shell_dismiss_directory_prompt(uint32_t id) {dismissed_prompt=id;}
void pxa_esp_ui_shell_back_directory_prompt(uint32_t id) {back_prompt=id;}
void pxa_esp_surface_runtime_modal_enter(void) {++modals;}
void pxa_esp_surface_runtime_modal_leave(void) {assert(modals);--modals;}
static void *allocate(void *context,size_t bytes) {
    (void)context;assert(allocation_count<8);
    void *p=calloc(1,bytes);assert(p);allocations[allocation_count++]=p;return p;
}
static pxa_bytes_t bytes(const char *p) {return (pxa_bytes_t){(const uint8_t *)p,strlen(p)};}
static pxa_status_t directory_entry(void *context,size_t index,uint8_t kind,pxa_bytes_t name) {
    unsigned *seen=context;assert(index==0 && !(*seen)++ && kind==PXA_FS_KIND_DIRECTORY);
    assert(name.size==5 && !memcmp(name.data,"Empty",5));return PXA_STATUS_OK;
}
static void directory_prompt_test(pxa_esp_fs_roots_t *roots,uint64_t epoch) {
    assert(!mkdir(CONFIG_PXA_MOUNT_POINT "/Picker",0700));
    assert(!mkdir(CONFIG_PXA_MOUNT_POINT "/Picker/Empty",0700));
    int file=open(CONFIG_PXA_MOUNT_POINT "/Picker/game.gb",O_CREAT|O_WRONLY,0600);assert(file>=0 && !close(file));
    assert(request_access(roots,1,9,bytes("Read ROMs"),1,1)==PXA_STATUS_UNSUPPORTED);
    assert(!request_access(roots,1,9,bytes("Read ROMs"),3,1));
    uint32_t prompt=roots->prompt_id;assert(prompt && posted_prompt==prompt && modals==1);
    pxa_esp_fs_roots_t contender=*roots;contender.prompt_id=0;
    assert(request_access(&contender,2,10,bytes("Another app"),3,1)==PXA_STATUS_BUSY);
    assert(!contender.prompt_id && g_choice.owner==roots);
    unsigned seen=0;size_t count=99;uint8_t more=1;
    assert(pxa_esp_storage_directory_entries(prompt+1,epoch,"Picker",0,12,&count,&more,directory_entry,&seen)==PXA_STATUS_CANCELLED);
    assert(!count && !more && !seen);
    assert(!pxa_esp_storage_directory_entries(prompt,epoch,"Picker",0,12,&count,&more,directory_entry,&seen));
    assert(count==1 && seen==1 && !more); /* ordinary files are never directory choices */
    assert(!pxa_esp_storage_directory_check(prompt,epoch,"Picker/Empty"));
    assert(!pxa_esp_storage_directory_check(prompt,epoch,""));
    assert(pxa_esp_storage_directory_check(prompt,epoch,"PXA/apps")==PXA_STATUS_DENIED);
    assert(pxa_esp_storage_directory_check(prompt,epoch,"../outside")!=PXA_STATUS_OK);
    assert(pxa_esp_storage_directory_check(prompt,epoch,"Picker/game.gb")!=PXA_STATUS_OK);
    assert(pxa_esp_storage_directory_check(prompt,UINT64_MAX,"Picker")!=PXA_STATUS_OK);
    assert(pxa_esp_storage_directory_check(prompt+1,epoch,"Picker")==PXA_STATUS_CANCELLED);
    char long_path[257];memset(long_path,'a',sizeof(long_path)-1);long_path[sizeof(long_path)-1]=0;
    assert(pxa_esp_storage_directory_check(prompt,epoch,long_path)==PXA_STATUS_LIMIT_EXCEEDED);
    assert(pxa_esp_fs_roots_back(roots) && back_prompt==prompt);
    assert(pxa_esp_storage_choose_directory(prompt,epoch,"Picker/Empty"));
    assert(!pxa_esp_storage_choose_directory(prompt,epoch,""));
    cancel_access(roots,2,9);assert(roots->prompt_id==prompt && modals==1);
    cancel_access(roots,1,9);assert(!roots->prompt_id && dismissed_prompt==prompt && !modals);
    assert(pxa_esp_storage_directory_check(prompt,epoch,"Picker")==PXA_STATUS_CANCELLED);
    assert(!pxa_esp_storage_choose_directory(prompt,epoch,"Picker"));
    assert(!request_access(roots,1,11,bytes("Receive media"),15,1));
    assert(!pxa_esp_storage_directory_check(roots->prompt_id,epoch,"Picker"));
    cancel_access(roots,1,11);
    assert(!unlink(CONFIG_PXA_MOUNT_POINT "/Picker/game.gb"));
    assert(!rmdir(CONFIG_PXA_MOUNT_POINT "/Picker/Empty") && !rmdir(CONFIG_PXA_MOUNT_POINT "/Picker"));
}
static void migrated_grant_test(pxa_esp_fs_roots_t *roots,pxa_fs_roots_backend_t *backend) {
    const char *mount=CONFIG_PXA_MOUNT_POINT "/grant-card";
    const char *relocated=CONFIG_PXA_MOUNT_POINT "/returned-card";
    char original[256]="PXA/media/",relative[256],absolute[768],namespace_root[512],marker[768];
    uint8_t publisher[32]={7},grant_id[16]={7};pxa_volume_info_t volume;
    memset(original+10,'0',64);original[11]='7';strcpy(original+74,"/game/roms");
    assert(!mkdir(mount,0700));
    assert(!pxa_esp_storage_register_fat(mount,"grant card","grant-card",10,4000000,3000000,3,4096));
    assert(!pxa_esp_storage_resolve_volume(mount,&volume));
    assert(snprintf(absolute,sizeof(absolute),"%s/%s",mount,original)<(int)sizeof(absolute));
    for(char *p=absolute+strlen(mount)+1;*p;++p)if(*p=='/') {*p=0;assert(!mkdir(absolute,0700) || errno==EEXIST);*p='/';}
    assert(!mkdir(absolute,0700));
    assert(snprintf(marker,sizeof(marker),"%s/game.gb",absolute)<(int)sizeof(marker));
    int fd=open(marker,O_WRONLY|O_CREAT|O_EXCL,0600);assert(fd>=0 && write(fd,"ROM",3)==3 && !close(fd));
    memset(roots->grants,0,sizeof(roots->grants));roots->persisted_mask=1;
    pxa_scoped_fs_grant_t *grant=&roots->grants[0];
    memcpy(grant->id,grant_id,16);grant->active=1;grant->revision=17;grant->rights=3;grant->volume_id=volume.id;
    strcpy(grant->relative_path,original);assert(save_grants(roots));
    memset(roots->grants,0,sizeof(roots->grants));roots->persisted_mask=0;load_grants(roots);
    assert(roots->persisted_mask==1 && grant->revision==17 && !strcmp(grant->relative_path,original));
    assert(snprintf(namespace_root,sizeof(namespace_root),"%s/PXA",mount)<(int)sizeof(namespace_root));
    assert(!pxa_esp_publisher_bind(namespace_root,&volume.id,"media",publisher,"lucinhu"));
    assert(access(absolute,F_OK)<0 && errno==ENOENT);
    void *directory=NULL,*file=NULL;uint32_t rights=0;pxa_fs_entry_t entry;uint64_t features;size_t count;uint8_t data[3];
    assert(!backend->open_root(backend->context,PXA_FS_ROOT_GRANT,grant_id,&directory,&rights) && rights==3);
    assert(!strcmp(grant->relative_path,original) && grant->revision==17); /* No persisted-path rewrite. */
    assert(!backend->open_at(backend->context,directory,bytes("game.gb"),PXA_FS_OPEN_READ,&file,&entry,&features));
    assert(!backend->read_at(backend->files.context,file,0,data,sizeof(data),&count) && count==3 && !memcmp(data,"ROM",3));
    backend->files.close(backend->files.context,file,PXA_FS_KIND_REGULAR);
    backend->files.close(backend->files.context,directory,PXA_FS_KIND_DIRECTORY);
    /* Missing media is never manufactured, and a removed/reinserted card
     * resolves by durable volume identity despite its changed path and epoch. */
    strcpy(relative,original);strcat(relative,"/missing");strcpy(grant->relative_path,relative);
    assert(backend->open_root(backend->context,PXA_FS_ROOT_GRANT,grant_id,&directory,&rights)!=PXA_STATUS_OK && !directory && !rights);
    assert(snprintf(marker,sizeof(marker),"%s/PXA/media/lucinhu/game/roms/missing",mount)<(int)sizeof(marker));
    assert(access(marker,F_OK)<0 && errno==ENOENT);strcpy(grant->relative_path,original);
    assert(!pxa_esp_storage_drain_volume(volume.mount_epoch) && !pxa_esp_storage_unregister_volume(volume.mount_epoch));
    assert(backend->open_root(backend->context,PXA_FS_ROOT_GRANT,grant_id,&directory,&rights)!=PXA_STATUS_OK && !directory && !rights);
    assert(!rename(mount,relocated));
    assert(!pxa_esp_storage_register_fat(relocated,"returned grant card","grant-card",10,4000000,3000000,3,4096));
    pxa_volume_info_t returned;assert(!pxa_esp_storage_resolve_volume(relocated,&returned));
    assert(returned.mount_epoch!=volume.mount_epoch && !memcmp(returned.id.bytes,volume.id.bytes,16));
    assert(!backend->open_root(backend->context,PXA_FS_ROOT_GRANT,grant_id,&directory,&rights));
    assert(!backend->open_at(backend->context,directory,bytes("game.gb"),PXA_FS_OPEN_READ,&file,&entry,&features));
    assert(!backend->read_at(backend->files.context,file,0,data,sizeof(data),&count) && count==3 && !memcmp(data,"ROM",3));
    backend->files.close(backend->files.context,file,PXA_FS_KIND_REGULAR);
    backend->files.close(backend->files.context,directory,PXA_FS_KIND_DIRECTORY);
    assert(snprintf(marker,sizeof(marker),"%s/PXA/media/lucinhu/.publisher.pxi",relocated)<(int)sizeof(marker));
    fd=open(marker,O_RDWR);assert(fd>=0);uint8_t changed=99;assert(pwrite(fd,&changed,1,15)==1 && !close(fd));
    assert(backend->open_root(backend->context,PXA_FS_ROOT_GRANT,grant_id,&directory,&rights)==PXA_STATUS_DENIED && !directory && !rights);
    assert(!strcmp(grant->relative_path,original) && grant->revision==17 && !memcmp(grant->id,grant_id,16));
    assert(!pxa_esp_storage_drain_volume(returned.mount_epoch) && !pxa_esp_storage_unregister_volume(returned.mount_epoch));
    assert(!unlink(marker));
    assert(snprintf(absolute,sizeof(absolute),"%s/PXA/media/lucinhu/game/roms/game.gb",relocated)<(int)sizeof(absolute));
    assert(!unlink(absolute));*strrchr(absolute,'/')=0;
    for(unsigned i=0;i<4;++i) {assert(!rmdir(absolute));*strrchr(absolute,'/')=0;}
    assert(snprintf(marker,sizeof(marker),"%s/volume.0.pxv",absolute)<(int)sizeof(marker) && !unlink(marker));
    assert(snprintf(marker,sizeof(marker),"%s/volume.1.pxv",absolute)<(int)sizeof(marker) && !unlink(marker));
    assert(!rmdir(absolute) && !rmdir(relocated));
    puts("Persisted media grants: authenticated old prefix, read after rename, stable token, unavailable/tampered/missing refusal and changed mount path recovery passed");
}
int main(void) {
    pxa_esp_fs_roots_t *roots;pxa_fs_roots_backend_t *backend;
    void *directory,*file;uint32_t rights;pxa_fs_entry_t entry;uint64_t features;
    size_t count;uint8_t data[8]={0},id[16]={0};pxa_volume_info_t info;
    assert(!mkdir(CONFIG_PXA_MOUNT_POINT,0700));
    assert(!pxa_esp_storage_register_fat(CONFIG_PXA_MOUNT_POINT,"test card","card",4,4000000,3000000,3,4096));
    assert(fat_space_queries==1);
    assert(!pxa_esp_storage_select_app_media(CONFIG_PXA_MOUNT_POINT));
    char selected[256],temporary[512];
    assert(!pxa_esp_storage_media_mount(selected,sizeof(selected)) && !selected[0]);
    assert(pxa_esp_storage_debug_path("PXA/media/test/quake/pak0.pak",false,temporary,sizeof(temporary)) &&
        !strcmp(temporary,CONFIG_PXA_MOUNT_POINT "/.pxa-pxadb-upload"));
    assert(!pxa_esp_storage_debug_path("PXA/system/fonts/font.ttf",false,NULL,0));
    assert(pxa_esp_storage_debug_path("PXA/system/fonts/font.ttf",true,NULL,0));
    assert(!pxa_esp_storage_debug_path("PXA/system",true,NULL,0));
    pxa_esp_fs_roots_config_t config={.allocate=allocate,.identity="test:quake",.name="Quake",.media_relative="PXA/media/test/quake"};
    assert(!pxa_esp_fs_roots_create(&config,&roots,&backend));
    assert(!(pxa_esp_fs_roots_features(roots)&PXA_FS_FEATURE_FILE_IMPORT));
    assert(!backend->request_import && !backend->cancel_import);
    assert(!pxa_esp_fs_roots_back(roots));
    roots->prompt_id=44;assert(pxa_esp_fs_roots_back(roots) && back_prompt==44);roots->prompt_id=0;
    assert(!backend->open_root(backend->context,PXA_FS_ROOT_APP_MEDIA,id,&directory,&rights));
    int native=open(CONFIG_PXA_MOUNT_POINT "/PXA/media/test/quake/pak0.pak",O_CREAT|O_WRONLY|O_EXCL,0600);
    assert(native>=0 && write(native,"PACK0123456789",14)==14 && !close(native));
    assert(!backend->open_at(backend->context,directory,bytes("pak0.pak"),PXA_FS_OPEN_READ,&file,&entry,&features));
    /* Root callbacks use the wrapper. File operations, including READ_AT,
     * use files.context as required by the public FS provider contract. */
    assert(backend->context!=backend->files.context);
    assert(!backend->read_at(backend->files.context,file,4,data,4,&count));
    assert(count==4 && !memcmp(data,"0123",4));
    assert(!backend->files.read(backend->files.context,file,data,4,&count));
    assert(count==4 && !memcmp(data,"PACK",4));
    assert(!backend->read_at(backend->files.context,file,100,data,4,&count) && !count);
    backend->files.close(backend->files.context,file,PXA_FS_KIND_REGULAR);
    backend->files.close(backend->files.context,directory,PXA_FS_KIND_DIRECTORY);
    pxa_esp_fs_roots_destroy(roots);
    while(allocation_count)free(allocations[--allocation_count]);
    assert(pxa_esp_storage_volumes(&info,1)==1);
    /* An install binds its own media volume even when the product's legacy
     * default points elsewhere. Late registration does not recreate Guests. */
    assert(!mkdir(CONFIG_PXA_MOUNT_POINT "/second",0700));
    const unsigned initial_queries=fat_space_queries;
    assert(!pxa_esp_storage_register_fat_cached(CONFIG_PXA_MOUNT_POINT "/second",
        "second card","card2",5,4000000,0,PXA_VOLUME_TOTAL_KNOWN,4096));
    pxa_volume_info_t volumes[2];assert(pxa_esp_storage_volumes(volumes,2)==2);
    uint64_t second_epoch=volumes[0].mount_epoch==info.mount_epoch?volumes[1].mount_epoch:volumes[0].mount_epoch;
    pxa_volume_info_t cached;
    assert(!pxa_esp_storage_volume(second_epoch,&cached));
    assert(cached.total_bytes==4000000 && cached.space_known==PXA_VOLUME_TOTAL_KNOWN &&
           (cached.capabilities&PXA_VOLUME_INSTALLABLE) && fat_space_queries==initial_queries);
    assert(pxa_esp_storage_debug_path("second/PXA/media/test/quake/pak0.pak",false,temporary,sizeof(temporary)) &&
        !strcmp(temporary,CONFIG_PXA_MOUNT_POINT "/second/.pxa-pxadb-upload"));
    config.media_mount_epoch=second_epoch;
    assert(!pxa_esp_fs_roots_create(&config,&roots,&backend));
    assert(!backend->open_root(backend->context,PXA_FS_ROOT_APP_MEDIA,id,&directory,&rights));
    native=open(CONFIG_PXA_MOUNT_POINT "/second/PXA/media/test/quake/pak0.pak",O_CREAT|O_WRONLY|O_EXCL,0600);
    assert(native>=0 && write(native,"SECOND",6)==6 && !close(native));
    assert(!backend->open_at(backend->context,directory,bytes("pak0.pak"),PXA_FS_OPEN_READ,&file,&entry,&features));
    assert(!backend->read_at(backend->files.context,file,0,data,6,&count) && count==6 && !memcmp(data,"SECOND",6));
    backend->files.close(backend->files.context,file,PXA_FS_KIND_REGULAR);
    backend->files.close(backend->files.context,directory,PXA_FS_KIND_DIRECTORY);
    pxa_esp_fs_roots_destroy(roots);while(allocation_count)free(allocations[--allocation_count]);
    assert(fat_space_queries==initial_queries);
    assert(!pxa_esp_storage_refresh_volume(second_epoch));
    assert(!pxa_esp_storage_volume(second_epoch,&cached));
    assert(cached.free_bytes==3000000 && cached.space_known==(PXA_VOLUME_TOTAL_KNOWN|PXA_VOLUME_FREE_KNOWN) &&
           fat_space_queries==initial_queries+1);
    char managed[256]="PXA/media/lucinhu-17982acd/quake/",absolute[768];
    const size_t generation_offset=strlen(managed);
    memset(managed+generation_offset,'b',64);strcpy(managed+generation_offset+64,"/package");
    config.media_relative=managed;
    assert(!pxa_esp_fs_roots_create(&config,&roots,&backend));
    assert(backend->open_root(backend->context,PXA_FS_ROOT_APP_MEDIA,id,&directory,&rights)==PXA_STATUS_UNAVAILABLE);
    assert(snprintf(absolute,sizeof(absolute),"%s/second/%s",CONFIG_PXA_MOUNT_POINT,managed)<(int)sizeof(absolute));
    assert(access(absolute,F_OK)!=0); /* No empty signed generation is made. */
    for(char *part=absolute+strlen(CONFIG_PXA_MOUNT_POINT)+1;*part;++part)if(*part=='/') {
        *part=0;assert(!mkdir(absolute,0700) || errno==EEXIST);*part='/';
    }
    assert(!mkdir(absolute,0700));
    assert(!backend->open_root(backend->context,PXA_FS_ROOT_APP_MEDIA,id,&directory,&rights));
    assert(rights==(PXA_FS_RIGHT_READ|PXA_FS_RIGHT_ENUMERATE));
    backend->files.close(backend->files.context,directory,PXA_FS_KIND_DIRECTORY);
    assert(!pxa_esp_storage_drain_volume(second_epoch));
    assert(!pxa_esp_storage_debug_path("second/PXA/media/test/quake/pak0.pak",false,NULL,0));
    assert(pxa_esp_storage_unregister_volume(second_epoch)==PXA_STATUS_BUSY);
    pxa_esp_fs_roots_destroy(roots);while(allocation_count)free(allocations[--allocation_count]);
    assert(!pxa_esp_storage_unregister_volume(second_epoch));
    for(unsigned i=0;i<4;++i) {assert(!rmdir(absolute));*strrchr(absolute,'/')=0;}
    assert(!unlink(CONFIG_PXA_MOUNT_POINT "/second/PXA/media/test/quake/pak0.pak"));
    assert(!rmdir(CONFIG_PXA_MOUNT_POINT "/second/PXA/media/test/quake"));
    assert(!rmdir(CONFIG_PXA_MOUNT_POINT "/second/PXA/media/test"));
    assert(!rmdir(CONFIG_PXA_MOUNT_POINT "/second/PXA/media"));
    assert(!unlink(CONFIG_PXA_MOUNT_POINT "/second/PXA/volume.0.pxv"));
    assert(!unlink(CONFIG_PXA_MOUNT_POINT "/second/PXA/volume.1.pxv"));
    assert(!rmdir(CONFIG_PXA_MOUNT_POINT "/second/PXA") && !rmdir(CONFIG_PXA_MOUNT_POINT "/second"));
    /* Persisted directory authority follows the activation's private root.
     * Recomputing the old unkeyed digest cannot forge a new grant. */
    assert(!mkdir(CONFIG_PXA_MOUNT_POINT "/PXA/apps",0700));
    pxa_esp_app_storage_t storage={.root=CONFIG_PXA_MOUNT_POINT "/PXA/apps",.key={1}};
    config.media_mount_epoch=info.mount_epoch;config.app_storage=&storage;config.user_directories=1;
    config.media_relative="PXA/media/test/quake";
    assert(!pxa_esp_fs_roots_create(&config,&roots,&backend));
    storage.media_epoch=info.mount_epoch;
    strcpy(roots->media_relative,"PXA/media/test/missing");
    assert(app_media_grant(roots)==PXA_STATUS_UNAVAILABLE);
    struct stat absent;assert(stat(CONFIG_PXA_MOUNT_POINT "/PXA/media/test/missing",&absent)<0);
    strcpy(roots->media_relative,"PXA/media/test/quake");
    assert(!app_media_grant(roots));storage.media_epoch=0;
    directory_prompt_test(roots,info.mount_epoch);
    roots->persisted_mask=1;roots->grants[0].active=1;roots->grants[0].id[0]=1;
    roots->grants[0].volume_id=info.id;roots->grants[0].revision=1;roots->grants[0].rights=3;
    strcpy(roots->grants[0].relative_path,"documents");
    assert(!strncmp(roots->store_path,storage.root,strlen(storage.root)) && save_grants(roots));
    pxa_scoped_fs_grant_t saved=roots->grants[0];
    memset(roots->grants[0].relative_path,'a',280);roots->grants[0].relative_path[280]=0;
    assert(!save_grants(roots));roots->grants[0]=saved;
    memset(roots->grants,0,sizeof(roots->grants));roots->persisted_mask=0;load_grants(roots);
    assert(roots->persisted_mask==1 && !strcmp(roots->grants[0].relative_path,"documents"));
    /* A persisted write grant keeps its rights and publishes through the
     * firmware's wrapped backend, whose root and file contexts differ. */
    assert(!mkdir(CONFIG_PXA_MOUNT_POINT "/documents",0700));
    roots->grants[0].rights=PXA_FS_RIGHT_READ|PXA_FS_RIGHT_ENUMERATE|PXA_FS_RIGHT_WRITE|PXA_FS_RIGHT_CREATE;
    assert(save_grants(roots));
    memset(roots->grants,0,sizeof(roots->grants));load_grants(roots);
    assert(!backend->open_root(backend->context,PXA_FS_ROOT_GRANT,saved.id,&directory,&rights));
    assert(rights==15);
    assert(!backend->open_at(backend->context,directory,bytes("clip.mp4"),PXA_FS_OPEN_STAGED,&file,&entry,&features));
    size_t written=0;
    assert(!backend->files.write(backend->files.context,file,(const uint8_t*)"clip",4,&written) && written==4);
    assert(!backend->publish(backend->files.context,file,written));
    backend->files.close(backend->files.context,file,PXA_FS_KIND_REGULAR);
    pxa_fs_root_info_t root_info;
    assert(!backend->query_root(backend->context,directory,&root_info));
    assert(root_info.capabilities & PXA_FS_ROOT_CAP_STAGED_REPLACE);
    assert(!backend->open_at(backend->context,directory,bytes("clip.mp4"),PXA_FS_OPEN_STAGED_REPLACE,&file,&entry,&features));
    assert(!backend->files.write(backend->files.context,file,(const uint8_t*)"updated",7,&written) && written==7);
    assert(!backend->publish(backend->files.context,file,written));
    backend->files.close(backend->files.context,file,PXA_FS_KIND_REGULAR);
    backend->files.close(backend->files.context,directory,PXA_FS_KIND_DIRECTORY);
    /* Simulate reset between the two FAT renames and reopen the grant. */
    assert(!mkdir(CONFIG_PXA_MOUNT_POINT "/documents/.pxa-restore",0700));
    assert(!rename(CONFIG_PXA_MOUNT_POINT "/documents/clip.mp4",
                   CONFIG_PXA_MOUNT_POINT "/documents/.pxa-restore/clip.mp4"));
    assert(!backend->open_root(backend->context,PXA_FS_ROOT_GRANT,saved.id,&directory,&rights));
    backend->files.close(backend->files.context,directory,PXA_FS_KIND_DIRECTORY);
    char replaced[8]={0};
    native=open(CONFIG_PXA_MOUNT_POINT "/documents/clip.mp4",O_RDONLY);assert(native>=0);
    assert(read(native,replaced,sizeof(replaced))==7 && !memcmp(replaced,"updated",7)); assert(!close(native));
    assert(!unlink(CONFIG_PXA_MOUNT_POINT "/documents/clip.mp4"));
    assert(!rmdir(CONFIG_PXA_MOUNT_POINT "/documents"));
    uint8_t encoded[GRANT_FILE_BYTES];native=open(roots->store_path,O_RDWR);assert(native>=0);
    assert(read(native,encoded,sizeof(encoded))==sizeof(encoded));encoded[16]^=8;
    assert(digest(encoded,sizeof(encoded)-32,encoded+sizeof(encoded)-32));
    assert(pwrite(native,encoded,sizeof(encoded),0)==sizeof(encoded) && !close(native));
    memset(roots->grants,0,sizeof(roots->grants));roots->persisted_mask=0;load_grants(roots);assert(!roots->persisted_mask);
    roots->grants[0]=saved;roots->persisted_mask=1;assert(save_grants(roots));
    storage.key[0]=2;memset(roots->grants,0,sizeof(roots->grants));roots->persisted_mask=0;load_grants(roots);
    assert(!roots->persisted_mask);storage.key[0]=1;load_grants(roots);assert(roots->persisted_mask==1);
    migrated_grant_test(roots,backend);
    assert(!unlink(roots->store_path));
    pxa_esp_fs_roots_destroy(roots);while(allocation_count)free(allocations[--allocation_count]);
    assert(!rmdir(CONFIG_PXA_MOUNT_POINT "/PXA/apps"));
    assert(!pxa_esp_storage_drain_volume(info.mount_epoch) && !pxa_esp_storage_unregister_volume(info.mount_epoch));
    assert(!unlink(CONFIG_PXA_MOUNT_POINT "/PXA/media/test/quake/pak0.pak"));
    assert(!rmdir(CONFIG_PXA_MOUNT_POINT "/PXA/media/test/quake"));
    assert(!rmdir(CONFIG_PXA_MOUNT_POINT "/PXA/media/test"));
    assert(!rmdir(CONFIG_PXA_MOUNT_POINT "/PXA/media"));
    assert(!unlink(CONFIG_PXA_MOUNT_POINT "/PXA/volume.0.pxv"));
    assert(!unlink(CONFIG_PXA_MOUNT_POINT "/PXA/volume.1.pxv"));
    assert(!rmdir(CONFIG_PXA_MOUNT_POINT "/PXA") && !rmdir(CONFIG_PXA_MOUNT_POINT));
    puts("ESP roots: READ_AT contexts/cursors, per-install media mounts and authenticated private directory grants passed");
    return 0;
}

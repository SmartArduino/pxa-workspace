#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "pxa_esp_publisher_directory.h"
#include "pxa_esp_record_seal.h"
#include "pxa/pxa_esp_storage.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef ESP_PLATFORM
#include "pxa/esp/pxa_esp_posix_shim.h"
#define open(...) pxa_esp_open(__VA_ARGS__)
#define openat pxa_esp_openat
#define close pxa_esp_close
#define fstat pxa_esp_fstat
#define fstatat pxa_esp_fstatat
#define mkdirat pxa_esp_mkdirat
#define renameat pxa_esp_renameat
#define unlinkat pxa_esp_unlinkat
#define fsync pxa_esp_fsync
#endif
/* Fixed byte encoding, independent of host alignment. The directory is allowed
 * at its canonical hash or its sealed name, so a power loss between the marker
 * commit and directory rename leaves exactly the same installation reachable. */
#define BODY_BYTES 105u
#define MARKER_BYTES (BODY_BYTES+32u)
#define MARKER ".publisher.pxi"
static const uint8_t magic[8]={'P','X','A','P','U','B',1,0};
static pxa_status_t error(void) {
    if(errno==ENOENT)return PXA_STATUS_NOT_FOUND;
    if(errno==ENOSPC)return PXA_STATUS_QUOTA_EXCEEDED;
    if(errno==ENOTDIR || errno==ELOOP)return PXA_STATUS_DENIED;
    return PXA_STATUS_IO_ERROR;
}
static int component(const char *s,size_t n) {
    if(!n || n>64 || !((s[0]>='a' && s[0]<='z') || (s[0]>='0' && s[0]<='9')))return 0;
    for(size_t i=0;i<n;++i)if(!((s[i]>='a' && s[i]<='z') || (s[i]>='0' && s[i]<='9') ||
        s[i]=='-' || s[i]=='_' || s[i]=='.'))return 0;
    return 1;
}
static void root_text(const uint8_t root[32],char text[65]) {
    static const char hex[]="0123456789abcdef";
    for(unsigned i=0;i<32;++i) {text[2*i]=hex[root[i]>>4];text[2*i+1]=hex[root[i]&15];}
    text[64]=0;
}
static int root_bytes(const char *text,uint8_t root[32]) {
    if(strlen(text)!=64)return 0;
    for(unsigned i=0;i<32;++i) {
        unsigned value=0;
        for(unsigned j=0;j<2;++j) {
            unsigned c=(unsigned char)text[2*i+j];
            if(c>='0' && c<='9')value=16*value+c-'0';
            else if(c>='a' && c<='f')value=16*value+c-'a'+10;
            else return 0;
        }
        root[i]=(uint8_t)value;
    }
    return 1;
}
static pxa_status_t tag(const pxa_volume_id_t *volume,const char *kind,const uint8_t *body,uint8_t out[32]) {
    uint8_t binding[21]={0};memcpy(binding,volume->bytes,16);memcpy(binding+16,kind,strlen(kind));
    static const uint8_t purpose[]="publisher-directory/1";
    return pxa_esp_record_seal((pxa_bytes_t){purpose,sizeof(purpose)-1},
        (pxa_bytes_t){binding,sizeof(binding)},(pxa_bytes_t){body,BODY_BYTES},out);
}
static int parent_directory(const char *root,const char *kind,int create) {
    int fd=open(root,O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
    if(fd<0)return -1;
    if(create && mkdirat(fd,kind,0700)!=0 && errno!=EEXIST) {int saved=errno;close(fd);errno=saved;return -1;}
    if(create && fsync(fd)!=0) {int saved=errno;close(fd);errno=saved;return -1;}
    int parent=openat(fd,kind,O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
    int saved=errno;close(fd);errno=saved;return parent;
}
static pxa_status_t read_marker(int parent,const char *name,const pxa_volume_id_t *volume,
    const char *kind,uint8_t body[MARKER_BYTES],int *foreign) {
    if(foreign)*foreign=0;
    int dir=openat(parent,name,O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
    if(dir<0)return error();
    int fd=openat(dir,MARKER,O_RDONLY|O_NOFOLLOW|O_CLOEXEC);int saved=errno;close(dir);errno=saved;
    if(fd<0)return error();
    struct stat st;pxa_status_t status=PXA_STATUS_DENIED;
    if(fstat(fd,&st)==0 && S_ISREG(st.st_mode) && st.st_size==MARKER_BYTES) {
        size_t done=0;
        while(done<MARKER_BYTES) {ssize_t n=read(fd,body+done,MARKER_BYTES-done);if(n<0 && errno==EINTR)continue;if(n<=0)break;done+=(size_t)n;}
        if(done==MARKER_BYTES && !memcmp(body,magic,8) && memchr(body+40,0,65) &&
            component((char *)body+40,strlen((char *)body+40))) {
            uint8_t expected[32]={0};char canonical[65];root_text(body+8,canonical);
            status=tag(volume,kind,body,expected);unsigned difference=0;
            for(unsigned i=0;i<32;++i)difference|=expected[i]^body[BODY_BYTES+i];
            if(status==PXA_STATUS_OK) {
                const int named=!strcmp(name,(char *)body+40) || !strcmp(name,canonical);
                if(foreign)*foreign=named && difference!=0;
                if(difference || !named)status=PXA_STATUS_DENIED;
            }
        }
    }
    if(close(fd)!=0 && status==PXA_STATUS_OK)status=error();
    return status;
}
static DIR *scan_directory(int directory) {
#ifdef ESP_PLATFORM
    return pxa_esp_opendirat(directory,".");
#else
    int copy=dup(directory);if(copy<0)return NULL;
    DIR *stream=fdopendir(copy);
    if(!stream) {int saved=errno;close(copy);errno=saved;}
    return stream;
#endif
}
static int missing_app(int parent,const char *name,const char *app) {
    int directory=openat(parent,name,O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
    if(directory<0)return 0;
    struct stat st;
    int absent=fstatat(directory,app,&st,AT_SYMLINK_NOFOLLOW)!=0 && errno==ENOENT;
    return close(directory)==0 && absent;
}
static pxa_status_t local_name(const pxa_volume_id_t *volume,const char *kind,
    const uint8_t root[32],char out[65]) {
    uint8_t body[BODY_BYTES]={0},digest[32];
    memcpy(body+8,root,32);
    pxa_status_t status=tag(volume,kind,body,digest);
    if(status==PXA_STATUS_OK) {
        char hex[65];root_text(digest,hex);
        snprintf(out,65,"pxa-local-%.32s",hex);
    }
    return status;
}
/* Find one unambiguous owner. Unclaimed directories can never become aliases.
 * An invalid claimed directory fails closed instead of creating empty saves. */
static pxa_status_t find_name(int parent,const pxa_volume_id_t *volume,const char *kind,
    const uint8_t root[32],const char *app,int preparing,char out[65],int *isolated) {
    char canonical[65];root_text(root,canonical);strcpy(out,canonical);
    if(isolated)*isolated=0;
    if(parent<0)return PXA_STATUS_OK;
    DIR *stream=scan_directory(parent);
    if(!stream)return error();
    pxa_status_t status=PXA_STATUS_OK;unsigned matches=0,unresolved=0;
    int foreign_seen=0,occupied=0;
    for(;;) {
        errno=0;struct dirent *entry=readdir(stream);if(!entry) {if(errno)status=error();break;}
        if(!component(entry->d_name,strlen(entry->d_name)))continue;
        int is_directory;
#ifdef ESP_PLATFORM
        if(entry->d_type==DT_DIR || entry->d_type==DT_REG)
            is_directory=entry->d_type==DT_DIR;
        else
#endif
        {
            struct stat metadata;
            if(fstatat(parent,entry->d_name,&metadata,AT_SYMLINK_NOFOLLOW)!=0) {status=error();break;}
            is_directory=S_ISDIR(metadata.st_mode);
        }
        if(!is_directory) {
            if(!strcmp(entry->d_name,canonical)) {status=PXA_STATUS_DENIED;break;}
            continue;
        }
        uint8_t record[MARKER_BYTES]={0};
        int foreign=0;
        pxa_status_t read_status=read_marker(parent,entry->d_name,volume,kind,record,&foreign);
        if(read_status==PXA_STATUS_NOT_FOUND) {
            if(strcmp(entry->d_name,canonical))continue;
        } else if(read_status==PXA_STATUS_OK) {
            if(memcmp(record+8,root,32))continue;
        } else if(read_status==PXA_STATUS_DENIED) {
            if(app && foreign && strcmp(entry->d_name,canonical)) {
                /* A portable card may contain another Host's sealed alias.
                 * Never use its contents as a locator. A fresh local home is
                 * possible when no foreign directory contains this app ID. */
                foreign_seen=1;
                if(!missing_app(parent,entry->d_name,app))occupied=1;
                continue;
            }
            if(!strcmp(entry->d_name,canonical) || !memcmp(record+8,root,32)) {status=read_status;break;}
            /* Do not let an unrelated broken namespace disable a verified
             * existing home. Without any owner, refuse to fabricate a new
             * save: the unreadable marker might have named this publisher. */
            ++unresolved;continue;
        } else {status=read_status;break;}
        if(++matches>1) {status=PXA_STATUS_DENIED;break;}
        strcpy(out,entry->d_name);
    }
    if(closedir(stream)!=0 && status==PXA_STATUS_OK)status=error();
    if(status==PXA_STATUS_OK && ((!matches && (unresolved || occupied)) || (preparing && occupied)))
        status=PXA_STATUS_DENIED;
    if(status==PXA_STATUS_OK && !matches && foreign_seen) {
        if(!isolated)return PXA_STATUS_DENIED;
        status=local_name(volume,kind,root,out);
        if(status==PXA_STATUS_OK)*isolated=1;
    }
    return status;
}
static pxa_status_t write_marker(int parent,const char *name,const uint8_t record[MARKER_BYTES]) {
    int dir=openat(parent,name,O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
    if(dir<0)return error();
    pxa_status_t status=PXA_STATUS_OK;
    if(unlinkat(dir,MARKER ".pending",0)!=0 && errno!=ENOENT)status=error();
    int fd=status==PXA_STATUS_OK?openat(dir,MARKER ".pending",O_WRONLY|O_CREAT|O_EXCL|O_NOFOLLOW|O_CLOEXEC,0600):-1;
    if(fd<0 && status==PXA_STATUS_OK)status=error();
    if(fd>=0) {
        size_t written=0;
        while(written<MARKER_BYTES) {
            ssize_t n=write(fd,record+written,MARKER_BYTES-written);
            if(n<0 && errno==EINTR)continue;
            if(n<=0) {status=error();break;}
            written+=(size_t)n;
        }
        if(status==PXA_STATUS_OK && fsync(fd)!=0)status=error();
        if(close(fd)!=0 && status==PXA_STATUS_OK)status=error();
    }
    /* An interrupted setup can leave its marker in this still hidden directory,
     * and FAT rename never replaces an existing file. */
    if(status==PXA_STATUS_OK && unlinkat(dir,MARKER,0)!=0 && errno!=ENOENT)status=error();
    if(status==PXA_STATUS_OK && renameat(dir,MARKER ".pending",dir,MARKER)!=0)status=error();
    if(status==PXA_STATUS_OK && fsync(dir)!=0)status=error();
    if(close(dir)!=0 && status==PXA_STATUS_OK)status=error();
    return status;
}
static pxa_status_t prepare_isolated(int parent,const pxa_volume_id_t *volume,
    const char *kind,const uint8_t root[32],const char *name) {
    char pending[65];snprintf(pending,sizeof(pending),".%.62s",name);
    if(mkdirat(parent,pending,0700)!=0 && errno!=EEXIST)return error();
    int dir=openat(parent,pending,O_RDONLY|O_DIRECTORY|O_NOFOLLOW|O_CLOEXEC);
    if(dir<0)return error();
    DIR *stream=scan_directory(dir);
    pxa_status_t status=stream?PXA_STATUS_OK:error();
    if(stream) {
        for(;;) {
            errno=0;struct dirent *entry=readdir(stream);
            if(!entry) {if(errno)status=error();break;}
            if(strcmp(entry->d_name,".") && strcmp(entry->d_name,"..") &&
                strcmp(entry->d_name,MARKER) && strcmp(entry->d_name,MARKER ".pending")) {
                status=PXA_STATUS_BUSY;break;
            }
        }
        if(closedir(stream)!=0 && status==PXA_STATUS_OK)status=error();
    }
    if(close(dir)!=0 && status==PXA_STATUS_OK)status=error();
    if(status!=PXA_STATUS_OK)return status;
    uint8_t record[MARKER_BYTES]={0};
    memcpy(record,magic,8);memcpy(record+8,root,32);strcpy((char *)record+40,name);
    status=tag(volume,kind,record,record+BODY_BYTES);
    if(status==PXA_STATUS_OK)status=write_marker(parent,pending,record);
    if(status!=PXA_STATUS_OK)return status;
    struct stat st;
    if(fstatat(parent,name,&st,AT_SYMLINK_NOFOLLOW)==0)return PXA_STATUS_BUSY;
    if(errno!=ENOENT || renameat(parent,pending,parent,name)!=0 || fsync(parent)!=0)return error();
    return PXA_STATUS_OK;
}
static pxa_status_t map_publisher(const char *pxa_root,const pxa_volume_id_t *volume,
    const char *kind,const char *locator,unsigned reverse,int install,int prepare,char *out,size_t capacity) {
    if(!pxa_root || !volume || !kind || (strcmp(kind,"apps") && strcmp(kind,"media")) || !locator || !out || !capacity)return PXA_STATUS_INVALID_ARGUMENT;
    const char *slash=strchr(locator,'/');
    if(!slash || strchr(slash+1,'/') || !component(locator,(size_t)(slash-locator)) || !component(slash+1,strlen(slash+1)))return PXA_STATUS_INVALID_ARGUMENT;
    char name[65],resolved[65];memcpy(name,locator,(size_t)(slash-locator));name[slash-locator]=0;
    int parent=parent_directory(pxa_root,kind,0);
    if(parent<0 && errno!=ENOENT)return error();
    uint8_t root[32],record[MARKER_BYTES];pxa_status_t status=PXA_STATUS_OK;
    if(reverse) {
        status=parent<0?PXA_STATUS_NOT_FOUND:read_marker(parent,name,volume,kind,record,NULL);
        if(status==PXA_STATUS_OK)root_text(record+8,resolved);
        else if(status==PXA_STATUS_NOT_FOUND && root_bytes(name,root)) {strcpy(resolved,name);status=PXA_STATUS_OK;}
    } else if(!root_bytes(name,root))status=PXA_STATUS_INVALID_ARGUMENT;
    else {
        int isolated;
        status=find_name(parent,volume,kind,root,slash+1,prepare,resolved,install?&isolated:NULL);
        if(status==PXA_STATUS_OK && isolated && prepare)
            status=prepare_isolated(parent,volume,kind,root,resolved);
    }
    if(parent>=0 && close(parent)!=0 && status==PXA_STATUS_OK)status=error();
    if(status==PXA_STATUS_OK) {int n=snprintf(out,capacity,"%s/%s",resolved,slash+1);if(n<0 || (size_t)n>=capacity)status=PXA_STATUS_LIMIT_EXCEEDED;}
    return status;
}
pxa_status_t pxa_esp_publisher_map(const char *pxa_root,const pxa_volume_id_t *volume,
    const char *kind,const char *locator,unsigned reverse,char *out,size_t capacity) {
    return map_publisher(pxa_root,volume,kind,locator,reverse,0,0,out,capacity);
}
pxa_status_t pxa_esp_publisher_prepare_home(const char *pxa_root,const pxa_volume_id_t *volume,
    const char *kind,const char *locator) {
    char physical[130];
    return map_publisher(pxa_root,volume,kind,locator,0,1,1,physical,sizeof(physical));
}
pxa_status_t pxa_esp_publisher_reserve(const char *pxa_root,const pxa_volume_id_t *volume,
    const char *kind,const uint8_t root[32],const char *handle,uint8_t migrate_existing) {
    if(!pxa_root || !volume || !root || !kind || (strcmp(kind,"apps") && strcmp(kind,"media")) ||
        !handle || strlen(handle)>24 || !component(handle,strlen(handle)) || handle[0]<'a' || handle[0]>'z')return PXA_STATUS_INVALID_ARGUMENT;
    int parent=parent_directory(pxa_root,kind,1);if(parent<0)return error();
    char existing[65],canonical[65],chosen[65];uint8_t record[MARKER_BYTES]={0};struct stat st;
    root_text(root,canonical);
    pxa_status_t status=find_name(parent,volume,kind,root,NULL,0,existing,NULL);
    if(status!=PXA_STATUS_OK)goto done;
    status=read_marker(parent,existing,volume,kind,record,NULL);
    if(status==PXA_STATUS_OK) {
        strcpy(chosen,(char *)record+40);
        if(!strcmp(existing,chosen))goto done;
        if(!migrate_existing) {status=PXA_STATUS_BUSY;goto done;}
    } else if(status==PXA_STATUS_NOT_FOUND) {
        if(!migrate_existing) {
            if(fstatat(parent,existing,&st,AT_SYMLINK_NOFOLLOW)==0) {status=PXA_STATUS_BUSY;goto done;}
            if(errno!=ENOENT) {status=error();goto done;}
        }
        for(unsigned digits=0;;digits=digits?digits+8:8) {
            if(digits>32) {status=PXA_STATUS_LIMIT_EXCEEDED;goto done;}
            if(digits)snprintf(chosen,sizeof(chosen),"%s-%.*s",handle,(int)digits,canonical);
            else strcpy(chosen,handle);
            if(fstatat(parent,chosen,&st,AT_SYMLINK_NOFOLLOW)!=0) {if(errno==ENOENT)break;status=error();goto done;}
        }
        memcpy(record,magic,8);memcpy(record+8,root,32);strcpy((char *)record+40,chosen);
        status=tag(volume,kind,record,record+BODY_BYTES);if(status!=PXA_STATUS_OK)goto done;
        /* Create or reuse only the full-root directory; never take over an
         * unclaimed human name. Commit the binding before the atomic rename. */
        if(mkdirat(parent,existing,0700)!=0 && errno!=EEXIST) {status=error();goto done;}
        status=write_marker(parent,existing,record);
        if(status!=PXA_STATUS_OK)goto done;
    } else goto done;
    if(fstatat(parent,chosen,&st,AT_SYMLINK_NOFOLLOW)==0) {status=PXA_STATUS_DENIED;goto done;}
    if(errno!=ENOENT) {status=error();goto done;}
    if(renameat(parent,existing,parent,chosen)!=0) {status=error();goto done;}
    if(fsync(parent)!=0)status=error();
done:
    if(close(parent)!=0 && status==PXA_STATUS_OK)status=error();
    return status;
}
pxa_status_t pxa_esp_publisher_bind(const char *pxa_root,const pxa_volume_id_t *volume,
    const char *kind,const uint8_t root[32],const char *handle) {
    return pxa_esp_publisher_reserve(pxa_root,volume,kind,root,handle,1);
}
static pxa_status_t publisher_path(uint64_t epoch,const char *kind,const char *locator,
    int install,char *out,size_t capacity) {
    pxa_volume_info_t volume;char root[PXA_ESP_STORAGE_PATH_BYTES+8],physical[130];
    pxa_status_t status=pxa_esp_storage_volume(epoch,&volume);
    if(status!=PXA_STATUS_OK)return status;
    if(volume.state!=PXA_VOLUME_READY || volume.ambiguous)return PXA_STATUS_UNAVAILABLE;
    status=pxa_esp_storage_volume_path(epoch,root,sizeof(root));if(status!=PXA_STATUS_OK)return status;
    size_t n=strlen(root);if(n+5>sizeof(root))return PXA_STATUS_LIMIT_EXCEEDED;memcpy(root+n,"/PXA",5);
    status=map_publisher(root,&volume.id,kind,locator,0,install,0,physical,sizeof(physical));
    if(status!=PXA_STATUS_OK)return status;
    int length=snprintf(out,capacity,"%s/%s/%s",root,kind,physical);
    return length<0 || (size_t)length>=capacity?PXA_STATUS_LIMIT_EXCEEDED:PXA_STATUS_OK;
}
pxa_status_t pxa_esp_publisher_path(uint64_t epoch,const char *kind,const char *locator,
    char *out,size_t capacity) {
    return publisher_path(epoch,kind,locator,0,out,capacity);
}
pxa_status_t pxa_esp_publisher_install_path(uint64_t epoch,const char *kind,const char *locator,
    char *out,size_t capacity) {
    return publisher_path(epoch,kind,locator,1,out,capacity);
}

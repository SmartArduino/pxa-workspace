#!/usr/bin/env python3
"""Boot the production catalog scan over an installation stored under a bare App ID."""
import argparse
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[5]
SDK = ROOT / "deps/pxa-system"
sys.path.insert(0, str(ROOT / "host/esp-idf/components/pxa_product/tests"))
from test_startup import function

FUNCTIONS = (
    "static int ensure_encoded_capacity(", "static int ensure_manifest_workspace_capacity(",
    "static int bind_store_result_buffers(", "static int is_directory(", "static int is_regular_file(",
    "static int safe_app_id(", "static int canonical_identity(", "static int filesystem_identity(",
    "static size_t manifest_stream_size(", "static int manifest_workspace_for_encoded(",
    "static int parse_manifest_file(", "static int manifest_publisher_root(",
    "static int manifest_matches_app_id(", "static int legacy_owner_matches(",
    "static void migrate_legacy_permissions(", "static int migrate_legacy_package(",
    "static void scan_installed(void)",
)

FIXTURE = r"""
#define _GNU_SOURCE
#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "pxa/package.h"
#include "pxa/posix/pxa_posix_installer.h"
#include "pxa/posix/pxa_posix_fs.h"
#include "pxa/openssl/pxa_openssl.h"
#include "pxa_app_locators.h"
#include "pxa_esp_package_limits.h"
#define PXA_ESP_PACKAGE_TAG "test"
#define ESP_LOGW(tag,...) ((void)printf(__VA_ARGS__),(void)puts(""))
#define ESP_LOGI(...) ((void)0)
#define MALLOC_CAP_SPIRAM 0
#define MALLOC_CAP_8BIT 0
#define heap_caps_realloc(p,n,c) realloc(p,n)
#define esp_alloc malloc
#define PXA_ESP_PACKAGE_MAX_PATH 512
#define PXA_ESP_PACKAGE_MAX_ASSET_PATH 700
#define PXA_ESP_PACKAGE_MAX_ID 65
#define PXA_ESP_PACKAGE_MAX_IDENTITY 130
static struct {
    void *manifest_workspace;size_t manifest_workspace_size;uint8_t *encoded;size_t encoded_capacity;
    pxa_package_limits_t limits;pxa_posix_installer_t *installer;
    char state_root[300],packages_root[400],data_root[400];size_t entry_count;pxa_app_locators_t locators;
} store,*g_store=&store;
static char catalogued[PXA_ESP_PACKAGE_MAX_PATH];
static bool old_disabled=true,new_disabled;
static pxa_status_t pxa_esp_permission_store_load(void *c,pxa_bytes_t i,pxa_bytes_t n,pxa_bytes_t s,pxa_permission_decision_t *d) {
    (void)c;(void)i;(void)n;(void)s;(void)d;return PXA_STATUS_NOT_FOUND;
}
static pxa_status_t pxa_esp_permission_store_save(void *c,pxa_bytes_t i,pxa_bytes_t n,pxa_bytes_t s,pxa_permission_decision_t d) {
    (void)c;(void)i;(void)n;(void)s;(void)d;return PXA_STATUS_OK;
}
static bool pxa_esp_package_policy_is_disabled(const char *identity) {return strchr(identity,':')?new_disabled:old_disabled;}
static bool pxa_esp_package_policy_set_enabled(const char *identity,bool enabled) {
    if(strchr(identity,':'))new_disabled=!enabled;else old_disabled=!enabled;
    return true;
}
static int refresh_entry_from_manifest(const char *app,const char *root,int staged,const pxa_package_manifest_t *manifest) {
    assert(!strcmp(app,"volume-test") && !staged && manifest);
    strcpy(catalogued,root);++store.entry_count;return 1;
}
// PRODUCTION
static void write_file(const char *name,const void *data,size_t size) {
    FILE *file=fopen(name,"wb");assert(file && fwrite(data,1,size,file)==size && !fclose(file));
}
int main(int argc,char **argv) {
    char path[900],command[1900],key_root[65],slot[450],saves[450];uint8_t der[256],root[32];
    assert(argc==2);
    snprintf(path,sizeof(path),"%s/publisher.der",argv[1]);
    FILE *file=fopen(path,"rb");assert(file);size_t size=fread(der,1,sizeof(der),file);fclose(file);
    static pxa_openssl_publisher_key_t key;key=(pxa_openssl_publisher_key_t){der,size};
    assert(!pxa_openssl_sha256(der,size,root));
    for(unsigned i=0;i<32;++i)snprintf(key_root+2*i,3,"%02x",root[i]);
    pxa_package_limits_init(&store.limits);
    /* Case 1: the first boot does it all. Case 2: an earlier firmware already
     * created the new slot and an empty data directory, but moved nothing.
     * Case 3: the new directory holds newer data, which is never replaced. */
    for(unsigned scenario=1;scenario<=3;++scenario) {
        printf("legacy migration scenario %u\n",scenario);
        snprintf(store.state_root,sizeof(store.state_root),"%s/state%u",argv[1],scenario);
        snprintf(store.packages_root,sizeof(store.packages_root),"%s/packages",store.state_root);
        snprintf(store.data_root,sizeof(store.data_root),"%s/data",store.state_root);
        snprintf(command,sizeof(command),"mkdir -p %s %s/volume-test %s/owners && cp -r %s/source1 %s/volume-test",
            store.packages_root,store.data_root,store.state_root,argv[1],store.packages_root);
        assert(!system(command));
        snprintf(path,sizeof(path),"%s/volume-test/Save.sav",store.data_root);write_file(path,"save",4);
        uint8_t owner[40]={'P','X','A','O',1};memcpy(owner+8,root,32);
        snprintf(path,sizeof(path),"%s/owners/volume-test",store.state_root);write_file(path,owner,sizeof(owner));
        pxa_posix_installer_config_t config={0};config.struct_size=sizeof(config);config.storage_root=store.state_root;
        config.trust=(pxa_openssl_trust_t){sizeof(config.trust),&key,1};config.verify=pxa_openssl_p256_verify;
        config.flags=PXA_POSIX_INSTALLER_FLAG_SKIP_LOCK|PXA_POSIX_INSTALLER_FLAG_REPAIR_CORRUPT|PXA_POSIX_INSTALLER_FLAG_COMPOSITE_IDENTITY;
        pxa_package_limits_init(&config.limits);
        size_t bytes=pxa_posix_installer_workspace_size(&config);void *workspace=malloc(bytes);
        assert(workspace && !pxa_posix_installer_init(workspace,bytes,&config,&store.installer));
        pxa_app_locators_init(&store.locators,NULL,NULL);
        old_disabled=true;new_disabled=false;
        uint8_t parsed_root[32];char storage[PXA_ESP_PACKAGE_MAX_IDENTITY];
        memcpy(parsed_root,root,32);assert(filesystem_identity(storage,sizeof(storage),parsed_root,"volume-test"));
        assert(strstr(storage,key_root));
        snprintf(slot,sizeof(slot),"%s/",store.packages_root);strncat(slot,storage,sizeof(slot)-strlen(slot)-1);
        snprintf(saves,sizeof(saves),"%s/",store.data_root);strncat(saves,storage,sizeof(saves)-strlen(saves)-1);
        if(scenario>1) {
            pxa_posix_installer_result_t installed={0};installed.struct_size=sizeof(installed);
            pxa_package_manifest_t *manifest=NULL;pxa_posix_install_disposition_t disposition;
            char source[600],output[PXA_ESP_PACKAGE_MAX_PATH];
            snprintf(source,sizeof(source),"%s/volume-test",store.packages_root);
            static uint8_t encoded[65536];
            size_t capacity=pxa_package_manifest_workspace_size(&store.limits);void *buffer=malloc(capacity);
            assert(buffer);installed.encoded=encoded;installed.encoded_capacity=sizeof(encoded);
            installed.manifest_workspace=buffer;installed.manifest_workspace_size=capacity;
            installed.manifest=&manifest;installed.root=output;installed.root_capacity=sizeof(output);
            pxa_posix_installer_identity_t expected={
                .publisher_key_id={root,32},.app_id={(const uint8_t *)"volume-test",11}};
            assert(!pxa_posix_installer_install_for_identity(store.installer,source,&expected,&installed,&disposition));
            assert(is_directory(slot) && !mkdir(saves,0700));free(buffer);
        }
        if(scenario==3) {snprintf(path,sizeof(path),"%s/newer",saves);write_file(path,"new",3);}
        catalogued[0]=0;scan_installed();
        const int complete=scenario!=3;
        assert(is_directory(slot) && store.entry_count>=(size_t)complete);
        snprintf(path,sizeof(path),"%s/Save.sav",saves);assert((access(path,F_OK)==0)==complete);
        snprintf(path,sizeof(path),"%s/volume-test",store.data_root);assert(is_directory(path)==(complete==0));
        snprintf(path,sizeof(path),"%s/volume-test",store.packages_root);assert(is_directory(path)==(complete==0));
        assert(old_disabled==(complete==0) && new_disabled==(complete!=0));
        if(complete) {assert(!strcmp(catalogued,slot));store.entry_count=0;scan_installed();assert(store.entry_count==1);}
        else {snprintf(path,sizeof(path),"%s/newer",saves);assert(!access(path,F_OK));}
        free(workspace);
    }
    free(store.encoded);free(store.manifest_workspace);
    puts("legacy Package migration: passed");return 0;
}
"""


def definition(source, signature):
    """The body, skipping a forward declaration of the same function."""
    for match in re.finditer(re.escape(signature), source):
        brace, semicolon = source.find("{", match.start()), source.find(";", match.start())
        if semicolon < 0 or brace < semicolon:
            return function(source[match.start():], signature)
    raise AssertionError(signature)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--libpxa", required=True)
    args = parser.parse_args()
    component = ROOT / "host/esp-idf/components/pxa"
    source = (component / "src/package/pxa_esp_package_store.c").read_text()
    bodies = "\n".join(definition(source, signature) for signature in FUNCTIONS)
    with tempfile.TemporaryDirectory(prefix="pxa-legacy-migration-") as temporary:
        temp = Path(temporary)
        (temp / "fixture.c").write_text(FIXTURE.replace("// PRODUCTION", bodies))
        flags = ["-std=gnu11", "-Wall", "-Wextra", "-Werror", "-Wno-format-truncation", "-g"]
        if os.environ.get("PXA_TEST_SANITIZERS") == "1":
            flags += ["-fsanitize=address,undefined", "-fno-omit-frame-pointer"]
        adapters = SDK / "libpxa/adapters"
        includes = [component / "src/package", component / "include", SDK / "libpxa/include", adapters / "include"]
        subprocess.run(["cc", *flags, "-Wno-error", "-c", str(adapters / "image/vendor/miniz.c"),
                        "-o", str(temp / "miniz.o")], check=True)
        subprocess.run(["cc", *flags, *(f"-I{path}" for path in includes), str(temp / "fixture.c"),
                        str(component / "src/package/pxa_app_locators.c"),
                        str(adapters / "posix/pxa_posix_installer.c"), str(adapters / "posix/pxa_posix_fs.c"),
                        str(adapters / "openssl/pxa_openssl.c"), str(temp / "miniz.o"), args.libpxa,
                        "-llz4", "-lcrypto", "-lm", "-o", str(temp / "test")], check=True)
        # Like the firmware, the fixture keeps its installers until the end.
        environment = {**os.environ, "ASAN_OPTIONS": "detect_leaks=0"}
        subprocess.run([sys.executable, str(component / "tests/test_installations.py"),
                        str(temp / "test"), str(SDK)], check=True, env=environment)


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""Check catalog entries while a card with a duplicate installation comes and goes."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[5]
sys.path.insert(0, str(ROOT / "host/esp-idf/components/pxa_product/tests"))
from test_startup import function

FUNCTIONS = (
    "static int safe_app_id(", "static int canonical_identity(", "static int filesystem_identity(",
    "static pxa_esp_package_entry_t *find_entry(", "static pxa_esp_package_entry_t *reserve_entry(",
    "static void remove_entry_at(", "static int catalog_volume_home(",
    "static pxa_status_t catalog_volume(", "pxa_status_t pxa_esp_card_catalog_attach(",
    "void pxa_esp_card_catalog_recheck(", "bool pxa_esp_card_catalog_detach(",
)

FIXTURE = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "pxa/package.h"
#include "pxa/posix/pxa_posix_app_store.h"
#include "pxa/volume.h"
#define PXA_ESP_STORAGE_MAX_VOLUMES 8
#define PXA_ESP_PACKAGE_TAG "test"
#define ESP_LOGW(tag,...) ((void)(tag),(void)printf(__VA_ARGS__),(void)puts(""))
#define MALLOC_CAP_SPIRAM 0
#define MALLOC_CAP_8BIT 0
#define heap_caps_realloc(p,n,c) realloc(p,n)
#define esp_alloc malloc
#define PXA_ESP_PACKAGE_MAX_PATH 512
#define PXA_ESP_PACKAGE_MAX_ASSET_PATH 700
#define PXA_ESP_PACKAGE_MAX_IDENTITY 130
#define PXA_ESP_PACKAGE_ENTRY_GROWTH 8
typedef struct {
    char id[65],identity[130],name[65],storage_key[130],root[512],publisher_handle[33];
    uint8_t publisher_key_id[32],has_publisher_key_id,install_id[16],manifest_sha256[32];
    uint8_t volume_local,ambiguous,archived,managed_media,card_app,installed,enabled,built_in,staged,has_private_data;
    uint64_t mount_epoch,install_generation,data_generation;
} pxa_esp_package_entry_t;
static struct {
    pxa_esp_package_entry_t *entries;size_t entry_count,entry_capacity;
    uint64_t catalogued_volumes[8];void *transaction_lock,*metadata_lock;
} store,*g_store=&store;
typedef struct {uint64_t epoch;size_t rejected;} volume_catalog_context_t;
typedef struct {uint64_t epoch;} pxa_esp_installations_t;
static pxa_esp_installations_t opened;
static int locks;static bool disabled_by_user;
static bool take_lock(void *lock) {(void)lock;++locks;return true;}
static void release_lock(void *lock) {(void)lock;--locks;}
static bool store_is_initialized(void) {return true;}
static void pxa_host_notify_catalog_changed(void) {assert(!locks);}
static int parse_manifest_file(const char *path,pxa_package_manifest_t **manifest) {
    (void)path;static pxa_package_manifest_t parsed;*manifest=&parsed;return 1;
}
static pxa_status_t pxa_esp_mbedtls_sha256(const uint8_t *data,size_t size,uint8_t out[32]) {
    (void)data;(void)size;memset(out,0,32);return PXA_STATUS_OK;
}
static int manifest_matches_app_id(const pxa_package_manifest_t *m,const char *app) {(void)m;(void)app;return 1;}
static int manifest_publisher_root(const pxa_package_manifest_t *m,uint8_t *out) {(void)m;memset(out,0,32);out[0]=7;return 1;}
static void update_installed_metadata(pxa_esp_package_entry_t *e,const pxa_package_manifest_t *m) {(void)e;(void)m;}
static void catalog_publisher_handle(volume_catalog_context_t *s,pxa_esp_package_entry_t *e,const pxa_package_manifest_t *m) {(void)s;(void)e;(void)m;}
static void collect_legacy_locator(const pxa_posix_app_home_t *home) {(void)home;}
static pxa_status_t pxa_esp_installations_open_read(uint64_t epoch,pxa_esp_installations_t **out) {opened.epoch=epoch;*out=&opened;return PXA_STATUS_OK;}
static pxa_status_t pxa_esp_installations_close(pxa_esp_installations_t **out) {*out=NULL;return PXA_STATUS_OK;}
/* Volumes 1 to 3 hold the same App. Volume 9 holds another one. */
static pxa_status_t pxa_esp_installations_visit(pxa_esp_installations_t *owner,
    int (*visitor)(void *,const pxa_posix_app_home_t *),void *context,size_t *invalid) {
    pxa_posix_app_home_t home;memset(&home,0,sizeof(home));
    home.record.publisher_root[0]=7;strcpy(home.record.app_id,owner->epoch==9?"other":"game");
    home.record.flags=owner->epoch==1 && disabled_by_user?0:PXA_INSTALL_RECORD_ENABLED;
    home.record.generation=1;home.record.install_id[0]=(uint8_t)owner->epoch;
    snprintf(home.home,sizeof(home.home),"/vol%u/home",(unsigned)owner->epoch);
    *invalid=0;visitor(context,&home);return PXA_STATUS_OK;
}
// PRODUCTION
static void expect(size_t count,uint64_t epoch,int enabled,int ambiguous) {
    assert(!locks && store.entry_count==count);
    const pxa_esp_package_entry_t *entry=NULL;
    for(size_t i=0;i<count;++i)if(!strcmp(store.entries[i].id,"game"))entry=&store.entries[i];
    assert(entry && entry->installed && entry->mount_epoch==epoch && entry->enabled==enabled && entry->ambiguous==ambiguous);
}
static void attach(uint64_t epoch) {assert(!pxa_esp_card_catalog_attach(epoch));}
int main(void) {
    for(unsigned card_first=0;card_first<2;++card_first) {
        store.entry_count=0;memset(store.catalogued_volumes,0,sizeof(store.catalogued_volumes));
        attach(card_first?2:1);attach(card_first?1:2);
        expect(1,card_first?2:1,0,1);
        assert(pxa_esp_card_catalog_detach(2));
        pxa_esp_card_catalog_recheck();expect(1,1,1,0);
        /* Unrelated cards never ask for the extra pass. */
        attach(9);expect(2,1,1,0);assert(!pxa_esp_card_catalog_detach(9));expect(1,1,1,0);
        /* The user's own choice survives, and two remaining copies still conflict. */
        disabled_by_user=true;attach(2);attach(3);
        assert(pxa_esp_card_catalog_detach(3));pxa_esp_card_catalog_recheck();expect(1,1,0,1);
        assert(pxa_esp_card_catalog_detach(2));pxa_esp_card_catalog_recheck();expect(1,1,0,0);
        disabled_by_user=false;
    }
    free(store.entries);
    puts("duplicate installation catalog: passed");return 0;
}
"""


def main():
    component = ROOT / "host/esp-idf/components/pxa"
    libpxa = ROOT / "deps/pxa-system/libpxa"
    source = (component / "src/package/pxa_esp_package_store.c").read_text()
    from test_legacy_migration import definition
    bodies = "\n".join(definition(source, signature) for signature in FUNCTIONS)
    with tempfile.TemporaryDirectory(prefix="pxa-card-catalog-") as temporary:
        fixture = Path(temporary, "fixture.c")
        fixture.write_text(FIXTURE.replace("// PRODUCTION", bodies))
        flags = ["-std=gnu11", "-Wall", "-Wextra", "-Werror", "-Wno-format-truncation", "-g"]
        if os.environ.get("PXA_TEST_SANITIZERS") == "1":
            flags += ["-fsanitize=address,undefined", "-fno-omit-frame-pointer"]
        binary = str(Path(temporary, "test"))
        subprocess.run(["cc", *flags, f"-I{libpxa / 'include'}", f"-I{libpxa / 'adapters/include'}",
                        str(fixture), str(libpxa / "adapters/posix/pxa_posix_app_home.c"), "-o", binary], check=True)
        subprocess.run([binary], check=True)


if __name__ == "__main__":
    main()

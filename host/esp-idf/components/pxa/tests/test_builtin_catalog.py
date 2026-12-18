#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Exercise built-in scan change reporting with real directories."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[5]
sys.path.insert(0, str(ROOT / "host/esp-idf/components/pxa_product/tests"))
from test_startup import function


FIXTURE = r'''
#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define PXA_ESP_PACKAGE_MAX_PATH 160
#define ESP_LOGW(...) ((void)0)
typedef struct {
    char identity[130], root[160], inbox_root[160];
    char staged_version[32], staged_icon_path[64];
    uint8_t publisher_key_id[32];
    unsigned installed, built_in, enabled, staged, staged_assets_available;
    unsigned has_staged_release_sequence, staged_release_sequence, staged_lineage_count;
    uint32_t builtin_scan_generation;
} pxa_esp_package_entry_t;
static struct {
    void *metadata_lock;
    const char *builtin_root;
    uint32_t builtin_scan_generation;
    size_t entry_count;
    pxa_esp_package_entry_t entries[1];
} store = {.builtin_root = "builtin"}, *g_store = &store;

static bool take_lock(void *lock) { (void)lock; return true; }
static void release_lock(void *lock) { (void)lock; }
static bool safe_app_id(const char *name) { return !strcmp(name, "app"); }
static bool is_directory(const char *path) {
    struct stat info;
    return !stat(path, &info) && S_ISDIR(info.st_mode);
}
static bool load_builtin_candidate(const char *name, pxa_esp_package_entry_t *out) {
    assert(safe_app_id(name));
    *out = (pxa_esp_package_entry_t){.identity = "publisher:app", .root = "builtin/app",
                                    .installed = 1, .built_in = 1};
    return true;
}
static pxa_esp_package_entry_t *find_entry(const char *identity) {
    assert(!strcmp(identity, "publisher:app"));
    return store.entry_count ? store.entries : NULL;
}
static pxa_esp_package_entry_t *reserve_entry(const char *name, const uint8_t *key) {
    (void)key;
    assert(safe_app_id(name));
    store.entry_count = 1;
    return store.entries;
}
static bool pxa_esp_package_policy_is_disabled(const char *identity) {
    assert(!strcmp(identity, "publisher:app"));
    return false;
}
static void remove_entry_at(size_t index) {
    assert(!index && store.entry_count == 1);
    store.entry_count = 0;
}

// PRODUCTION

int main(void) {
    size_t available, rejected;
    assert(!scan_builtins(&available, &rejected) && !available && !rejected);
    assert(!mkdir("builtin", 0700));
    assert(!scan_builtins(&available, &rejected) && !available && !rejected);
    assert(!mkdir("builtin/app", 0700));
    assert(scan_builtins(&available, &rejected) && available == 1 && !rejected);
    assert(store.entries[0].enabled && store.entries[0].built_in);

    store.entries[0].built_in = 0;
    assert(!scan_builtins(&available, &rejected) && available == 1 && !rejected);
    store.entries[0].built_in = 1;
    store.entries[0].staged = 1;
    assert(!rmdir("builtin/app"));
    assert(scan_builtins(&available, &rejected) && !available && !rejected);
    assert(store.entry_count == 1 && store.entries[0].staged && !store.entries[0].installed);
    assert(!scan_builtins(&available, &rejected) && !available && !rejected);
    puts("Built-in catalog: empty scans and installed overrides skip refresh; installs and removals refresh");
}
'''


def main():
    store = ROOT / "host/esp-idf/components/pxa/src/package/pxa_esp_package_store.c"
    scan = function(store.read_text(), "static bool scan_builtins(")
    with tempfile.TemporaryDirectory(prefix="pxa-builtin-scan-") as directory:
        work = Path(directory)
        source = work / "scan.c"
        binary = work / "scan"
        source.write_text(FIXTURE.replace("// PRODUCTION", scan))
        subprocess.run([os.environ.get("CC", "clang"), "-std=c99", "-Wall", "-Wextra", "-Werror",
                        "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
                        str(source), "-o", str(binary)], check=True)
        subprocess.run([str(binary)], cwd=work, check=True)


if __name__ == "__main__":
    main()

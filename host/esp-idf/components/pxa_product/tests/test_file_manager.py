#!/usr/bin/env python3
"""Run the firmware file manager with a mount hidden from its parent directory."""
import json
import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[5]

FIXTURE = r"""
#include <algorithm>
#include <cassert>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <strings.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>
#include "pxa/pxa_esp_storage.h"
#include "pxsys/reference_lvgl.h"

static const std::string root = CONFIG_PXA_MOUNT_POINT;
static const std::string card = root + "/sdcard";
static bool mounted = true;
static bool has_parent_entry = false;
static bool parent_unavailable = false;
static DIR* parent_directory = nullptr;
static DIR* failing_directory = nullptr;
static bool fail_read = false;
static std::string package_path;

static void CopyText(char* output, size_t capacity, const char* input) {
    snprintf(output, capacity, "%s", input);
}

size_t pxa_esp_storage_volumes(pxa_volume_info_t* output, size_t capacity) {
    assert(capacity >= 2);
    output[0] = {};
    output[0].mount_epoch = 1;
    output[0].capabilities = PXA_VOLUME_READ | PXA_VOLUME_WRITE;
    if (!mounted) return 1;
    output[1] = {};
    output[1].mount_epoch = 2;
    output[1].capabilities = PXA_VOLUME_READ | PXA_VOLUME_WRITE |
        PXA_VOLUME_REMOVABLE | PXA_VOLUME_CASE_INSENSITIVE;
    strcpy(output[1].name, "SD card");
    return 2;
}

pxa_status_t pxa_esp_storage_volume_path(uint64_t epoch, char* output,
                                         size_t capacity) {
    if (epoch != 1 && (epoch != 2 || !mounted)) return PXA_STATUS_UNAVAILABLE;
    CopyText(output, capacity, (epoch == 1 ? root : card).c_str());
    return PXA_STATUS_OK;
}

static bool on_card(const char* path) {
    return strncmp(path, card.c_str(), card.size()) == 0 &&
           (path[card.size()] == '/' || path[card.size()] == '\0');
}

pxa_status_t pxa_esp_storage_resolve_volume(const char* path,
                                           pxa_volume_info_t* volume) {
    *volume = {};
    if (mounted && on_card(path))
        volume->capabilities = PXA_VOLUME_CASE_INSENSITIVE;
    return PXA_STATUS_OK;
}

static bool pxa_host_request_install_package_file(const char* path) {
    package_path = path;
    return true;
}

static DIR* fixture_open(const char* path) {
    if (path == root && parent_unavailable) {
        errno = ENODEV;
        return nullptr;
    }
    DIR* directory = opendir(path);
    if (path == root) parent_directory = directory;
    if (path == card + "/damaged") failing_directory = directory;
    return directory;
}

static dirent* fixture_read(DIR* directory) {
    if (directory == failing_directory && fail_read) {
        errno = EIO;
        return nullptr;
    }
    dirent* entry;
    do {
        entry = readdir(directory);
    } while (entry && directory == parent_directory && !has_parent_entry &&
             strcmp(entry->d_name, "sdcard") == 0);
    return entry;
}

static int fixture_close(DIR* directory) {
    if (directory == parent_directory) parent_directory = nullptr;
    if (directory == failing_directory) failing_directory = nullptr;
    return closedir(directory);
}

static int fixture_rename(const char* source, const char* destination) {
    if (on_card(source) != on_card(destination)) {
        errno = EXDEV;
        return -1;
    }
    return rename(source, destination);
}

// A case-insensitive card finds "Case.jpg" when only "case.jpg" exists.
static int fixture_stat(const char* path, struct stat* info) {
    if (path == card + "/Case.jpg" && stat(path, info) != 0)
        return stat((card + "/case.jpg").c_str(), info);
    return stat(path, info);
}

#define stat(path, info) fixture_stat(path, info)
#define opendir fixture_open
#define readdir fixture_read
#define closedir fixture_close
#define rename fixture_rename
// PRODUCTION
#undef stat
#undef opendir
#undef readdir
#undef closedir
#undef rename

static void write_file(const std::string& path) {
    FILE* file = fopen(path.c_str(), "wb");
    assert(file && fputs("photo data", file) >= 0 && fclose(file) == 0);
}

int main() {
    assert(mkdir(card.c_str(), 0700) == 0);
    write_file(card + "/photo.jpg");
    for (unsigned i = 0; i < PXSYS_REFERENCE_FILE_ENTRY_MAX + 2; ++i)
        write_file(root + "/internal-" + std::to_string(i));
    pxsys_reference_file_entry_t entries[PXSYS_REFERENCE_FILE_ENTRY_MAX];
    const size_t capacity = sizeof(entries) / sizeof(*entries);
    assert(ListFiles(nullptr, "", entries, capacity) == capacity);
    assert(entries[0].is_mount && entries[0].is_directory);
    assert(!strcmp(entries[0].path, "/sdcard"));
    assert(!strcmp(entries[0].name, "SD card"));
    const auto count = ListFiles(nullptr, "", nullptr, 0);
    has_parent_entry = true;
    assert(ListFiles(nullptr, "", nullptr, 0) == count);
    parent_unavailable = true;
    assert(ListFiles(nullptr, "", entries, capacity) == 1 && entries[0].is_mount);
    parent_unavailable = false;
    assert(ListFiles(nullptr, "//sdcard/", entries, capacity) == 1);
    assert(!entries[0].is_mount && !entries[0].is_directory && entries[0].size == 10);
    assert(!strcmp(entries[0].path, "/sdcard/photo.jpg"));
    assert(mkdir((card + "/folder").c_str(), 0700) == 0);
    assert(ListFiles(nullptr, "/sdcard", entries, capacity) == 2);
    const auto& folder = entries[entries[0].is_directory ? 0 : 1];
    assert(folder.is_directory && !folder.modified_unix_seconds && FileModified(nullptr, folder.path));
    assert(ListFiles(nullptr, "/sdcard/missing", entries, capacity) == PXSYS_REFERENCE_FILE_LIST_ERROR);

    assert(!ManageFile(nullptr, "//sdcard/", nullptr, PXSYS_REFERENCE_FILE_ACTION_DELETE));
    assert(!ManageFile(nullptr, "/sdcard", "/other", PXSYS_REFERENCE_FILE_ACTION_RENAME));
    assert(!ManageFile(nullptr, "/sdcard/../internal-0", nullptr, PXSYS_REFERENCE_FILE_ACTION_DELETE));
    assert(ManageFile(nullptr, nullptr, "/sdcard/Pictures", PXSYS_REFERENCE_FILE_ACTION_MKDIR));
    assert(ManageFile(nullptr, "/sdcard/photo.jpg", "/photo.jpg", PXSYS_REFERENCE_FILE_ACTION_COPY));
    assert(ManageFile(nullptr, "/photo.jpg", "/sdcard/Pictures/copied.jpg",
                      PXSYS_REFERENCE_FILE_ACTION_MOVE));
    assert(access((root + "/photo.jpg").c_str(), F_OK) != 0);
    assert(ManageFile(nullptr, "/sdcard/Pictures/copied.jpg", "/sdcard/Pictures/renamed.jpg",
                      PXSYS_REFERENCE_FILE_ACTION_RENAME));
    assert(ManageFile(nullptr, "/sdcard/Pictures/renamed.jpg", nullptr,
                      PXSYS_REFERENCE_FILE_ACTION_DELETE));
    assert(!ManageFile(nullptr, "/sdcard/Pictures", "/sdcard/pictures/nested",
                       PXSYS_REFERENCE_FILE_ACTION_COPY));

    write_file(card + "/case.jpg");
    assert(!ManageFile(nullptr, "/sdcard/case.jpg", "/sdcard/Case.jpg", PXSYS_REFERENCE_FILE_ACTION_COPY));
    assert(!ManageFile(nullptr, "/sdcard/case.jpg", "/sdcard/case.jpg", PXSYS_REFERENCE_FILE_ACTION_RENAME));
    assert(!ManageFile(nullptr, "/sdcard/case.jpg", "/sdcard/photo.jpg", PXSYS_REFERENCE_FILE_ACTION_RENAME));
    assert(ManageFile(nullptr, "/sdcard/case.jpg", "/sdcard/Case.jpg", PXSYS_REFERENCE_FILE_ACTION_RENAME));
    assert(access((card + "/case.jpg").c_str(), F_OK) != 0);
    write_file(card + "/game.pxa");
    assert(RequestFileInstall(nullptr, "/sdcard/game.pxa") &&
           package_path == card + "/game.pxa");
    assert(mkdir((card + "/damaged").c_str(), 0700) == 0);
    write_file(card + "/damaged/file");
    fail_read = true;
    assert(!ManageFile(nullptr, "/sdcard/damaged", "/transfer", PXSYS_REFERENCE_FILE_ACTION_MOVE));
    assert(access((card + "/damaged/file").c_str(), F_OK) == 0);
    assert(access((root + "/transfer").c_str(), F_OK) != 0);
    fail_read = false;

    mounted = false;
    has_parent_entry = false;
    assert(ListFiles(nullptr, "", entries, 1) == 1 && !entries[0].is_mount);
    puts("Files: hidden SD mount, capacity, child operations, mount protection and failed move passed");
}
"""


def main():
    source = (ROOT / "host/esp-idf/components/pxa_product/src/pxa_product.cc").read_text()
    start = source.index("bool BuildAbsolutePath(")
    private_usage = source.index("bool AppDataSize(", start)
    file_actions = source.index("bool RequestFileInstall(", private_usage)
    end = source.index("#endif  // CONFIG_PXSYS_REFERENCE_UI_BUILTIN_SETTINGS", start)
    includes = [
        "host/esp-idf/components/pxa/include",
        "firmware/managed_components/lvgl__lvgl",
        "deps/pxa-system/libpxa/include",
        "deps/pxa-system/ui/reference/lvgl/include",
        "deps/pxa-system/system/core/include",
        "deps/pxa-system/system/runtimes/native/include",
        "deps/pxa-system/system/standard/include",
    ]
    with tempfile.TemporaryDirectory(prefix="pxa-files-") as directory:
        output = Path(directory)
        mount = output / "storage"
        mount.mkdir()
        test_source = output / "files.cc"
        test_source.write_text(
            FIXTURE.replace("// PRODUCTION", source[start:private_usage] + source[file_actions:end]), encoding="utf-8"
        )
        binary = output / "files"
        subprocess.run([
            os.environ.get("CXX", "clang++"), "-std=c++17", "-Wall", "-Wextra", "-Werror",
            "-DLV_CONF_SKIP=1", f"-DCONFIG_PXA_MOUNT_POINT={json.dumps(str(mount))}",
            "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
            *(f"-I{ROOT / include}" for include in includes),
            str(test_source), "-o", str(binary),
        ], check=True)
        subprocess.run([str(binary)], check=True)


if __name__ == "__main__":
    main()

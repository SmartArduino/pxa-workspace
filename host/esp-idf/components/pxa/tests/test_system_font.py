#!/usr/bin/env python3
"""Exercise the real migration code, using OpenSSL for the mbedTLS interface."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[5]
with tempfile.TemporaryDirectory(prefix="pxa-font-") as workspace:
    work = Path(workspace)
    internal, sd = work / "internal", work / "sd"
    (work / "mbedtls").mkdir()
    (work / "sdkconfig.h").write_text(f'#define CONFIG_PXA_MOUNT_POINT "{internal}"\n')
    (work / "mbedtls/md.h").write_text(r'''
#include <openssl/evp.h>
typedef struct { EVP_MD_CTX *ctx; } mbedtls_md_context_t;
typedef EVP_MD mbedtls_md_info_t;
#define MBEDTLS_MD_SHA256 1
static inline void mbedtls_md_init(mbedtls_md_context_t *c) { c->ctx=0; }
static inline const mbedtls_md_info_t *mbedtls_md_info_from_type(int t) { (void)t; return EVP_sha256(); }
static inline int mbedtls_md_setup(mbedtls_md_context_t *c,const EVP_MD *m,int h) { (void)m;(void)h;c->ctx=EVP_MD_CTX_new();return c->ctx?0:-1; }
static inline int mbedtls_md_starts(mbedtls_md_context_t *c) { return EVP_DigestInit_ex(c->ctx,EVP_sha256(),0)==1?0:-1; }
static inline int mbedtls_md_update(mbedtls_md_context_t *c,const unsigned char *p,size_t n) { return EVP_DigestUpdate(c->ctx,p,n)==1?0:-1; }
static inline int mbedtls_md_finish(mbedtls_md_context_t *c,unsigned char *p) { return EVP_DigestFinal_ex(c->ctx,p,0)==1?0:-1; }
static inline void mbedtls_md_free(mbedtls_md_context_t *c) { EVP_MD_CTX_free(c->ctx); }
''')
    (work / "main.c").write_text(r'''
#include "pxa/pxa_esp_system_font.h"
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
int __real_fsync(int);
int __wrap_fsync(int fd) { return getenv("FAIL_SYNC")?-1:__real_fsync(fd); }
int __real_rename(const char *,const char *);
int __wrap_rename(const char *a,const char *b) { return getenv("FAIL_RENAME")?-1:__real_rename(a,b); }
int main(int argc,char **argv) {
    if(argc==2) { puts(pxa_esp_system_font_path()); return 0; }
    if(argc!=3) return 2;
    int ok=pxa_esp_system_font_prepare(argv[1],atoi(argv[2])!=0);
    printf("%d\n%s\n",ok,pxa_esp_system_font_path()); return 0;
}
''')
    compile_args = [os.environ.get("CC", "cc"), "-std=gnu11", "-Wall", "-Wextra", "-Werror",
        "-fsanitize=address,undefined", "-g", "-I"+str(work),
        "-I"+str(ROOT / "host/esp-idf/components/pxa/include"),
        str(ROOT / "host/esp-idf/components/pxa/src/services/pxa_esp_system_font.c"),
        str(work / "main.c"), "-Wl,--wrap=fsync", "-Wl,--wrap=rename", "-lcrypto", "-o", str(work / "test")]
    subprocess.run(compile_args, check=True)
    filename = "noto_sans_cjk_common.ttf"
    original = ROOT / "factory/base/system/fonts"
    destination = sd / "PXA/system/fonts"
    def reset():
        shutil.rmtree(internal, ignore_errors=True)
        shutil.rmtree(sd, ignore_errors=True)
        (internal / "system").mkdir(parents=True)
        shutil.copytree(original, internal / "system/fonts")
        sd.mkdir()
    def run(ok, reclaim=True, expected_filename=None, use_sd=None, **faults):
        result = subprocess.run([str(work / "test"), str(sd), str(int(reclaim))],
            env={**os.environ, **faults}, text=True, capture_output=True, check=True)
        lines = result.stdout.splitlines()
        assert lines[0] == str(int(ok)), result.stdout
        if use_sd is None:
            use_sd = ok and reclaim
        expected = destination if use_sd else internal / "system/fonts"
        assert lines[1] == str(expected / (expected_filename or filename)), result.stdout
    reset()
    run(True)
    assert not (internal / "system/fonts" / filename).exists()
    for name in [filename, "NOTICE", "OFL.txt", "OFL-Latin.txt"]:
        assert (destination / name).read_bytes() == (original / name).read_bytes()
    run(True)  # Reboot with only the SD font remaining.
    (destination / filename).write_bytes(b"tampered")
    run(False)  # Damaged removable font never becomes a selected resource.
    reset(); run(True, reclaim=False)
    assert (internal / "system/fonts" / filename).read_bytes() == (destination / filename).read_bytes()
    (internal / "system/fonts" / filename).unlink()
    run(True, reclaim=False, use_sd=True)
    for fault in ("FAIL_SYNC", "FAIL_RENAME"):
        reset(); run(False, **{fault: "1"})
        assert (internal / "system/fonts" / filename).read_bytes() == (original / filename).read_bytes()
        assert not (destination / ".font-copy").exists()
    reset(); destination.mkdir(parents=True)
    (destination / filename).write_bytes(b"another font")
    run(False)
    assert (destination / filename).read_bytes() == b"another font"
    assert (internal / "system/fonts" / filename).exists()
    reset(); shutil.rmtree(sd); run(False)
    assert not sd.exists()  # No internal fallback directory masquerading as SD.
    reset(); (internal / "system/fonts" / filename).write_bytes(b"custom font")
    run(False)
    assert (internal / "system/fonts" / filename).read_bytes() == b"custom font"
    reset()
    (internal / "system/fonts" / filename).unlink()
    filename = "pxa_sans_sc_common.woff"
    packed = ROOT / "factory/variants/compact-fonts" / filename
    shutil.copyfile(packed, internal / "system/fonts" / filename)
    result = subprocess.run([str(work / "test"), "--path"], capture_output=True, text=True, check=True)
    assert result.stdout.strip() == str(internal / "system/fonts" / filename)
    run(False, FAIL_SYNC="1")
    assert (internal / "system/fonts" / filename).read_bytes() == packed.read_bytes()
    run(True)
    assert (destination / filename).read_bytes() == packed.read_bytes()
    assert not (internal / "system/fonts" / filename).exists()
    for name in ["NOTICE", "OFL.txt", "OFL-Latin.txt"]:
        assert (destination / name).read_bytes() == (original / name).read_bytes()
    run(True)
    (destination / filename).write_bytes(b"tampered")
    run(False, expected_filename="noto_sans_cjk_common.ttf")
    # Recompile for GameKit with persistent, process-independent test NVS.
    (work / "esp_log.h").write_text('#define ESP_LOGI(...) fputs("hit",stderr)\n')
    (work / "nvs.h").write_text(r'''
#include <stdio.h>
typedef int nvs_handle_t;
#define NVS_READONLY 0
#define NVS_READWRITE 1
#define ESP_OK 0
#define nvs_open(ns,mode,handle) ((*(handle)=1),0)
#define nvs_close(handle) ((void)(handle))
#define nvs_commit(handle) 0
static inline int nvs_get_blob(int h,const char *key,void *data,size_t *size) {
    (void)h;(void)key;
    FILE *f=fopen("stamp","rb");
    if(!f)return -1;
    size_t n=fread(data,1,*size,f);
    fclose(f);return n==*size?0:-1;
}
static inline int nvs_set_blob(int h,const char *key,const void *data,size_t size) {
    (void)h;(void)key;
    FILE *f=fopen("stamp","wb");
    if(!f)return -1;
    size_t n=fwrite(data,1,size,f);
    fclose(f);return n==size?0:-1;
}
''')
    subprocess.run(compile_args + ["-DPXA_FACTORY_FONT_STAMP=1"], check=True)
    filename = "noto_sans_cjk_common.ttf"
    def prepare(reclaim, hit, selected):
        r = subprocess.run([str(work / "test"), str(sd), str(int(reclaim))], cwd=work,
                           text=True, capture_output=True, check=True)
        assert r.stderr == ("hit" if hit else ""), r.stderr
        assert r.stdout.splitlines() == ["1", str(selected)], r.stdout
    reset()
    factory = internal / "system/fonts" / filename
    prepare(False, False, factory)
    prepare(False, True, factory)
    # A full-size modified SD file must never be selected from the hint.
    with (destination / filename).open("r+b") as f:
        f.write(b"changed!")
    prepare(False, True, factory)
    run(False, reclaim=True)
    assert factory.exists()
    shutil.copyfile(original / filename, destination / filename)
    times = factory.stat()
    with factory.open("r+b") as f:
        f.write(b"changed!")
    os.utime(factory, ns=(times.st_atime_ns, times.st_mtime_ns))
    prepare(False, False, destination / filename)
    shutil.copyfile(original / filename, factory)
    os.utime(factory, ns=(times.st_atime_ns, times.st_mtime_ns + 5000000000))
    prepare(False, False, factory)
    prepare(False, True, factory)
    prepare(True, False, destination / filename)
    assert not factory.exists()
print("System font migration: copy, hash, reboot, tamper, rollback and no-card tests passed")

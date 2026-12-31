#!/usr/bin/env python3
"""Deliver system replies and events to the Package that asked, and only to it."""
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[5]
sys.path.insert(0, str(ROOT / "host/esp-idf/components/pxa_product/tests"))
from test_startup import function

FIXTURE = r"""
#define ESP_PLATFORM 1
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "pxa/runtime.h"
#include "pxa/pxa_host.h"
enum {PXA_ESP_HOST_CMD_SYSTEM_COMPLETE,PXA_ESP_HOST_CMD_SYSTEM_EVENT};
#ifndef PXA_SYSTEM_FILE_VIEW_EVENT
#define PXA_SYSTEM_FILE_VIEW_EVENT 0x8fff
#endif
// TYPES
typedef struct {
    uint8_t type;
    union {
        struct {pxa_host_system_response_t *response;} system_complete;
        struct {pxa_host_system_event_t *event;} system_event;
    } payload;
} pxa_esp_host_command_t;
static struct {
    int initialized;
    struct {pxa_runtime_t *runtime;char active_identity[PXA_HOST_PACKAGE_ID_MAX];pxa_component_t active_component;} activation;
} g_host;
static pxa_esp_host_command_t queued;static int pending,completed,posted,drained;
static bool post_command(const pxa_esp_host_command_t *command) {assert(!pending);queued=*command;pending=1;return true;}
static int request_active(const pxa_runtime_t *r,pxa_component_t c,pxa_request_token_t t) {assert(r);return c==5 && t==77;}
static pxa_status_t request_complete(pxa_runtime_t *r,pxa_component_t c,pxa_request_token_t t,pxa_status_t s,const void *p,size_t n) {
    assert(r && c==5 && t==77 && !s && n==3 && !memcmp(p,"yes",3));++completed;return PXA_STATUS_OK;
}
static pxa_status_t event_post(pxa_runtime_t *r,pxa_component_t c,uint16_t service,uint16_t opcode,pxa_request_token_t t,pxa_bytes_t p,int reliable,int flags) {
    assert(r && c==5 && service==17 && opcode==0x8001 && !t && p.size==2 && !memcmp(p.data,"hi",2) && reliable && !flags);
    ++posted;return PXA_STATUS_OK;
}
#define pxa_request_is_active request_active
#define pxa_request_complete request_complete
#define pxa_request_cancel(...) PXA_STATUS_OK
#define pxa_event_post_message event_post
static int drain_active_events(void) {++drained;return 0;}
static void post_file_view(pxa_component_t c,pxa_bytes_t b) {(void)c;(void)b;assert(0);}
// PRODUCTION
static void run(const pxa_host_system_caller_t *caller) {
    completed=posted=drained=0;
    assert(pxa_host_complete_system_request(caller,77,PXA_STATUS_OK,"yes",3) && pending);
    pending=0;complete_system_request(queued.payload.system_complete.response);
    assert(pxa_host_post_system_event(caller,0x8001,0,"hi",2) && pending);
    pending=0;post_system_event(queued.payload.system_event.event);
}
int main(void) {
    pxa_host_system_caller_t caller={0},other;
    memset(caller.publisher_root,0xab,sizeof(caller.publisher_root));
    strcpy(caller.app_id,"com.example.app");strcpy(caller.component_id,"main");caller.runtime_component=5;
    g_host.initialized=1;g_host.activation.runtime=(pxa_runtime_t *)&g_host;g_host.activation.active_component=5;
    for(unsigned i=0;i<32;++i)strcpy(g_host.activation.active_identity+2*i,"ab");
    strcat(g_host.activation.active_identity,":com.example.app");
    run(&caller);assert(completed==1 && posted==1 && drained==1);
    /* Another publisher may use the same App ID. It must get nothing. */
    other=caller;other.publisher_root[0]=1;run(&other);assert(!completed && !posted);
    other=caller;strcpy(other.app_id,"com.example.next");run(&other);assert(!completed && !posted);
    other.app_id[0]=0;
    assert(!pxa_host_complete_system_request(&other,77,PXA_STATUS_OK,NULL,0) && !pending);
    assert(!pxa_host_post_system_event(NULL,0x8001,0,NULL,0) && !pending);
    puts("System replies: matching publisher and App, foreign callers and invalid keys passed");
    return 0;
}
"""


def main():
    runtime = ROOT / "host/esp-idf/components/pxa/src/runtime"
    host = (runtime / "pxa_esp_host.c").read_text()
    facade = (runtime / "pxa_host.c").read_text()
    types = "\n".join(re.search(r"typedef struct \{[^}]*\} " + name + ";", host)[0] for name in (
        "pxa_host_system_response_t", "pxa_host_system_event_t"))
    production = "\n".join(function(host, signature) for signature in (
        "static void complete_system_request(", "static void post_system_event(",
        "bool pxa_esp_host_complete_system_request(", "bool pxa_esp_host_post_system_event("))
    production += "\n" + "\n".join(function(facade, signature) for signature in (
        "static bool format_identity_key(", "bool pxa_host_complete_system_request(",
        "bool pxa_host_post_system_event("))
    component = ROOT / "host/esp-idf/components/pxa"
    with tempfile.TemporaryDirectory(prefix="pxa-system-reply-") as directory:
        unit = Path(directory, "reply.c")
        unit.write_text(FIXTURE.replace("// TYPES", types).replace("// PRODUCTION", production))
        binary = str(Path(directory, "reply"))
        subprocess.run([os.environ.get("CC", "cc"), "-std=gnu11", "-Wall", "-Wextra", "-Werror",
                        "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
                        *(f"-I{path}" for path in (component / "include", component / "tests/esp_stubs",
                          ROOT / "deps/pxa-system/libpxa/include", ROOT / "deps/pxa-system/libpxa/adapters/include")),
                        str(unit), str(ROOT / "deps/pxa-system/libpxa/src/core/wire.c"),
                        "-o", binary], check=True)
        subprocess.run([binary], check=True)


if __name__ == "__main__":
    main()

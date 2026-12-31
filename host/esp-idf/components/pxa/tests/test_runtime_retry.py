#!/usr/bin/env python3
"""Give up on a runtime stack that never fits internal RAM."""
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
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#define ESP_LOGE(...) ((void)0)
#define ESP_LOGW(...) ((void)0)
#define ESP_LOGI(tag,format,value) ((void)(value))
#define portENTER_CRITICAL(lock) ((void)0)
#define portEXIT_CRITICAL(lock) ((void)0)
#define ESP_OK 0
#define ESP_TIMER_TASK 0
typedef void *esp_timer_handle_t;
typedef struct {void (*callback)(void *);void *arg;int dispatch_method;const char *name;} esp_timer_create_args_t;
static struct {int initialized;void *queue;int runtime_started,runtime_starting;} g_host;
static int armed,attempts,fits_after,unavailable;
static int esp_timer_create(const esp_timer_create_args_t *args,esp_timer_handle_t *timer) {
    assert(args->callback);*timer=&armed;return ESP_OK;
}
/* Starting a running one-shot timer is an error, like on the device. */
static int esp_timer_start_once(esp_timer_handle_t timer,uint64_t us) {
    assert(timer==&armed && us);if(armed)return -1;
    armed=1;return ESP_OK;
}
static int start_runtime_thread(void) {++attempts;return fits_after && attempts>=fits_after;}
static void pxa_host_catalog_bootstrapped(bool ready) {assert(!ready);++unavailable;}
static void schedule_runtime_retry(void);
// PRODUCTION
static int run(int fits) {
    g_host.initialized=1;g_host.queue=&g_host;g_host.runtime_started=0;
    attempts=armed=unavailable=0;fits_after=fits;
    int fired=0,started=start_runtime_services_or_retry();
    assert(started==(fits==1));
    while(armed) {armed=0;assert(++fired<1000);runtime_retry_cb(NULL);}
    assert(g_host.runtime_started==(fits!=0));
    return fired;
}
int main(void) {
    assert(run(1)==0 && !unavailable);
    assert(run(4)==3 && !unavailable);
    for(int i=0;i<2;++i)assert(run(0)==PXA_ESP_HOST_RUNTIME_RETRY_ATTEMPTS && unavailable==1);
    g_host.initialized=0;armed=0;assert(!start_runtime_services_or_retry() && !armed);
    puts("Runtime start: immediate, delayed and abandoned starts passed");
    return 0;
}
"""


def main():
    source = (ROOT / "host/esp-idf/components/pxa/src/runtime/pxa_esp_host.c").read_text()
    production = "\n".join(re.findall(r"^#define PXA_ESP_HOST_RUNTIME_RETRY_\w+ .*$", source, re.M))
    production += "\n#define PXA_ESP_HOST_TAG \"test\"\nstatic unsigned runtime_task_stack_size(void) {return 0;}\n"
    production += "\n".join(re.findall(r"^static .*\bs_runtime_retry_\w+ = .*;$", source, re.M)) + "\n"
    production += "\n".join(function(source, signature) for signature in (
        "static int start_runtime_services(void) {", "static void runtime_retry_cb(void* arg) {",
        "static void schedule_runtime_retry(void) {", "static int start_runtime_services_or_retry(void) {"))
    production = "static void runtime_retry_cb(void *arg);\n" + production
    with tempfile.TemporaryDirectory(prefix="pxa-runtime-retry-") as directory:
        unit = Path(directory, "retry.c")
        unit.write_text(FIXTURE.replace("// PRODUCTION", production))
        binary = str(Path(directory, "retry"))
        subprocess.run([os.environ.get("CC", "cc"), "-std=gnu11", "-Wall", "-Wextra", "-Werror",
                        "-Wno-unused-value", str(unit), "-o", binary], check=True)
        subprocess.run([binary], check=True)


if __name__ == "__main__":
    main()

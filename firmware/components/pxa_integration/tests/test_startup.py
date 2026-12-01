#!/usr/bin/env python3
"""Run the production startup, catalog bootstrap and font-loader bodies.

Only hardware/service boundaries are mocked. Extracting function bodies
lets this host test exercise actual initialization order without ESP-IDF/RTOS.
Use --integration-source to demonstrate the pre-fix regression.
"""
from pathlib import Path
import argparse
import os
import re
import subprocess
import tempfile


def function(source: str, signature: str) -> str:
    begin = source.index(signature)
    masked = re.sub(r'"(?:\\.|[^"\\])*"|\'(?:\\.|[^\'\\])*\'|//[^\n]*|/\*.*?\*/',
                    lambda m: ' ' * len(m[0]), source, flags=re.S)
    start = masked.index('{', begin)
    depth = 1
    end = start + 1
    while depth:
        depth += (masked[end] == '{') - (masked[end] == '}')
        end += 1
    return source[begin:end]


FIXTURE = r'''
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>
#define CONFIG_LV_USE_FREETYPE 1
#define CONFIG_PXADB_ENABLED 1
#define PXA_ESP_HOST_CJK_FONT_PATH "/font.ttf"
#define PXA_ESP_HOST_TAG "host-test"
#define LV_FREETYPE_FONT_RENDER_MODE_BITMAP 0
#define LV_FREETYPE_FONT_STYLE_NORMAL 0
#define CONFIG_PXA_MOUNT_POINT "/pxa"
constexpr int PXA_STATUS_OK=0;
const char* pxa_esp_system_font_path() { return PXA_ESP_HOST_CJK_FONT_PATH; }
const char* pxa_esp_host_ui_font_path() { return PXA_ESP_HOST_CJK_FONT_PATH; }
const char* kTag = "startup-test";
uint32_t esp_log_timestamp() { return 0; }
template <typename... Args> void IgnoreLog(Args&&...) {}
#define ESP_LOGI(...) IgnoreLog(__VA_ARGS__)
#define ESP_LOGW(...) ((void)0)
#define ESP_LOGE(...) ((void)0)
struct lv_font_t { const lv_font_t* fallback; unsigned line_height; };
struct lv_display_t { unsigned dpi = 130; } panel;
unsigned requested_dpi, last_pixels, host_calls, shell_calls, profile_reads;
unsigned initialize_calls, mounted_calls, lock_depth, initial_frames;
unsigned diagnostics_calls, runtime_calls, pxadb_starts;
unsigned media_queries, media_selections;
bool display_available, host_success, initialized, mounted;
bool media_selected, media_select_success=true;
int pxa_esp_storage_media_mount(char*, std::size_t size) {
    assert(initialized && size>=5); ++media_queries;
    return media_selected?PXA_STATUS_OK:-1;
}
int pxa_esp_storage_select_app_media(const char* mount) {
    assert(initialized && !std::strcmp(mount,CONFIG_PXA_MOUNT_POINT));
    ++media_selections;
    return media_select_success?PXA_STATUS_OK:-1;
}
bool clock_ready, clock_success=true;
bool pxa_system_clock_initialize() { assert(initialized); clock_ready=clock_success; return clock_success; }
std::vector<unsigned> font_pixels;
lv_display_t* lv_display_get_default() { return &panel; }
unsigned lv_display_get_dpi(lv_display_t* d) { assert(lock_depth); return d->dpi; }
void lv_display_set_dpi(lv_display_t* d, unsigned dpi) { assert(lock_depth); d->dpi=dpi; }
void lv_lock() { ++lock_depth; }
void lv_unlock() { assert(lock_depth); --lock_depth; }
bool g_bound;
unsigned overlay_bindings, overlay_refreshes;
void provide_plane() {}
void pxa_esp_surface_set_system_alpha_provider(void (*callback)(),void*) {
    assert(lock_depth && callback==provide_plane); ++overlay_bindings;
}
void pxa_esp_system_overlay_refresh() { assert(lock_depth); ++overlay_refreshes; }
// OVERLAY_BIND
lv_font_t* lv_freetype_font_create(const char*, int, unsigned size, int) {
    assert(lock_depth); // font caches are shared with the running boot screen
    static lv_font_t font{};
    last_pixels=size; font_pixels.push_back(size); font.line_height=size+3; return &font;
}
// FONT_LOADER
struct pxsys_display_profile_t { unsigned width, height, density_dpi; };
struct pxa_product_profile_t { std::size_t struct_size; bool mount_storage; };
struct pxa_board_port_t {
    void* context;
    bool initialize_before_storage;
    bool (*initialize)(void*);
    lv_display_t* (*display)(void*);
    void (*display_profile)(void*, pxsys_display_profile_t*);
    bool (*set_level)(void*, int, unsigned);
    bool (*lock_display)(void*, unsigned);
    void (*unlock_display)(void*);
    void (*show_initial_frame)(void*);
    bool (*configure_diagnostics)(void*);
    void (*prepare_catalog_storage)(void*);
} board;
void* g_system;
struct { bool has_volume, has_brightness; unsigned volume, brightness; } g_preferences{};
constexpr int PXSYS_LEVEL_CONTROL_VOLUME=0, PXSYS_LEVEL_CONTROL_BRIGHTNESS=1;
const pxa_board_port_t* pxa_board_current() { return &board; }
bool initialize(void*) { ++initialize_calls; initialized=true; return true; }
bool MountPxaStorage() { ++mounted_calls; mounted=true; return true; }
lv_display_t* display(void*) { assert(initialized); return display_available?&panel:nullptr; }
void profile(void*, pxsys_display_profile_t* out) {
    assert(initialized); ++profile_reads; *out={480,480,requested_dpi};
}
bool pxa_host_initialize() {
    ++host_calls; assert(initialized && clock_ready);
    if(!host_success)return false;
    for(unsigned sp : {12u,14u,16u,20u,24u,28u}) {
        assert(load_ui_font(sp,nullptr));
        unsigned expected=(sp*(requested_dpi?requested_dpi:160)+80)/160;
        if(last_pixels!=expected)
            std::fprintf(stderr,"DPI=%u, %u sp: got %u px, expected %u px\n",requested_dpi,sp,last_pixels,expected);
        assert(last_pixels==expected); // fails if fonts saw LVGL's default 130 DPI
    }
    return true;
}
void ShowStartupRecovery(const pxa_board_port_t*) {}
void LoadUserPreferences() {}
void ShowInitialFrame(void*) {
    assert(shell_calls==1 && !lock_depth && !diagnostics_calls && !runtime_calls && !pxadb_starts);
    ++initial_frames;
}
bool ConfigureDiagnostics(void*) {
    assert(initial_frames==1 && !runtime_calls && !pxadb_starts);
    ++diagnostics_calls;
    return true;
}
bool lvgl_port_lock(unsigned) { return true; }
void lvgl_port_unlock() {}
bool CreateSystem(const pxa_board_port_t*,const pxa_product_profile_t*,
                  const pxsys_display_profile_t& input) {
    ++shell_calls; assert(host_calls==1 && profile_reads==1);
    assert(panel.dpi==(requested_dpi?requested_dpi:160));
    assert(input.density_dpi==panel.dpi && input.width==480 && input.height==480);
    g_system=&panel; return true;
}
// The baseline signature is accepted so the same test can prove old order fails.
bool CreateSystem(const pxa_board_port_t*,const pxa_product_profile_t*) {
    ++shell_calls; return true;
}
using esp_err_t = int;
constexpr esp_err_t ESP_OK = 0;
constexpr int PXSYS_REFERENCE_PXADB = 2;
bool pxadb_enabled = false;
bool pxa_board_performance_get(int option) {
    assert(option == PXSYS_REFERENCE_PXADB);
    return pxadb_enabled;
}
namespace pxadb {
esp_err_t Start() {
    assert(initial_frames==1 && diagnostics_calls==1 &&
           runtime_calls==PXA_START_RUNTIME_BEFORE_PXADB);
    ++pxadb_starts;
    return ESP_OK;
}
void Stop() {}
}
bool pxa_host_start_runtime() {
    assert(shell_calls==1 && initial_frames==1 && diagnostics_calls==1);
    assert(pxadb_starts==unsigned(pxadb_enabled && !PXA_START_RUNTIME_BEFORE_PXADB));
    ++runtime_calls;
    return true;
}
extern "C" void pxa_integration_stop() { g_system=nullptr; }
// STARTUP

struct Board {
    int64_t sd_power_on_at_us_ = 0, mounted_at = 0;
    bool radio_ready = false;
    unsigned radio_waits = 0;
    bool WaitForRadio() { ++radio_waits; return radio_ready; }
    void MountSd(int64_t deadline) { assert(!mounted_at); mounted_at=deadline; }
    void PrepareCatalogStorage();
};
// BOARD_STORAGE

struct { void* runtime_task; } g_host{};
#define portENTER_CRITICAL(...) ((void)0)
#define portEXIT_CRITICAL(...) ((void)0)
#define CONFIG_PXA_RUNTIME_TASK_AFFINITY 1
#define CONFIG_PXA_RUNTIME_TASK_PRIORITY 5
using StackType_t = uint8_t;
void* xTaskGetCurrentTaskHandle() { return &g_host; }
int xPortGetCoreID() { return 1; }
unsigned runtime_task_stack_size() { return 32000; }
unsigned uxTaskGetStackHighWaterMark(void*) { return 8192; }
using pxa_status_t=int;
enum { Prepare=1, CleanupCache, Discover, Recover, Builtins, Publish, Run };
std::vector<int> catalog_steps;
bool discover_success;
void prepare_catalog_storage(void* context) {
    assert(context==&board && g_host.runtime_task && initial_frames==1);
    catalog_steps.push_back(Prepare);
}
void pxa_esp_store_cache_cleanup() { catalog_steps.push_back(CleanupCache); }
bool pxa_esp_package_store_discover() {
    assert(initial_frames==1 && g_host.runtime_task);
    catalog_steps.push_back(Discover);
    return discover_success;
}
pxa_status_t pxa_esp_package_store_recover_transfers(size_t*,size_t*) {
    catalog_steps.push_back(Recover);
    return PXA_STATUS_OK;
}
void pxa_esp_package_store_sync_builtins() { catalog_steps.push_back(Builtins); }
void pxa_host_catalog_bootstrapped(bool ready) {
    assert(ready==discover_success);
    catalog_steps.push_back(Publish);
}
void run() { catalog_steps.push_back(Run); }
// RUNTIME

int main() {
    pxa_esp_system_overlay_bind();
    pxa_esp_system_overlay_bind();
    assert(overlay_bindings==1 && overlay_refreshes==1 && lock_depth==0);
    for(unsigned dpi : {305u,0u,80u,130u,160u,216u,480u}) {
        for(bool early : {false,true}) {
          for(unsigned media_case : {0u,1u,2u}) {
            requested_dpi=dpi; panel.dpi=130; g_system=nullptr;
            host_calls=shell_calls=profile_reads=initialize_calls=mounted_calls=lock_depth=initial_frames=0;
            media_queries=media_selections=0;
            media_selected=media_case==0; media_select_success=media_case==1;
            display_available=host_success=true; initialized=mounted=clock_ready=false; font_pixels.clear();
            pxadb_enabled=early;
            pxadb_starts=diagnostics_calls=runtime_calls=0;
            board={nullptr,early,initialize,display,profile,nullptr,nullptr,nullptr,ShowInitialFrame,ConfigureDiagnostics,nullptr};
            pxa_product_profile_t product{sizeof(pxa_product_profile_t),true};
            assert(pxa_integration_start(&product));
            assert(pxadb_starts==unsigned(pxadb_enabled));
            assert(initial_frames==1 && diagnostics_calls==1 && runtime_calls==1);
            assert(initialize_calls==1 && mounted_calls==1 && font_pixels.size()==6 && lock_depth==0);
            assert(media_queries==1 && media_selections==(media_selected?0u:1u));
          }
        }
    }
    g_system=nullptr; display_available=false; host_calls=shell_calls=0;
    pxa_product_profile_t product{sizeof(pxa_product_profile_t),true};
    assert(!pxa_integration_start(&product) && host_calls==0 && shell_calls==0);
    display_available=true; host_success=false; host_calls=shell_calls=0;
    assert(!pxa_integration_start(&product) && host_calls==1 && shell_calls==0);
    host_success=true; clock_success=false; host_calls=shell_calls=0;
    assert(!pxa_integration_start(&product) && host_calls==0 && shell_calls==0);
    clock_success=true; initialized=mounted=clock_ready=false;
    host_calls=shell_calls=profile_reads=initialize_calls=mounted_calls=initial_frames=0;
    pxadb_starts=diagnostics_calls=runtime_calls=0;
    product.mount_storage=false;
    assert(pxa_integration_start(&product));
    assert(clock_ready && !mounted && mounted_calls==0 && initialize_calls==1);
    assert(lock_depth==0);
    for (bool present : {false,true}) {
        for (bool discovered : {false,true}) {
            board.context=&board;
            board.prepare_catalog_storage=present ? prepare_catalog_storage : nullptr;
            discover_success=discovered;
            catalog_steps.clear();
            thread_main(nullptr);
            std::vector<int> expected;
            if (present) expected.push_back(Prepare);
            expected.insert(expected.end(), {CleanupCache, Discover});
            if (discovered) expected.insert(expected.end(), {Recover, Builtins});
            expected.insert(expected.end(), {Publish, Run});
            assert(catalog_steps==expected && !g_host.runtime_task);
        }
    }
    Board card;
    card.PrepareCatalogStorage();
    assert(card.radio_waits==0 && card.mounted_at==0);
    card.sd_power_on_at_us_=123;
    card.PrepareCatalogStorage();
    assert(card.radio_waits==1 && card.mounted_at==0 && card.sd_power_on_at_us_==0);
    card.sd_power_on_at_us_=456;
    card.radio_ready=true;
    card.PrepareCatalogStorage();
    card.PrepareCatalogStorage();
    assert(card.radio_waits==2 && card.mounted_at==456 && card.sd_power_on_at_us_==0);
    std::puts("Production startup/font loader: density, mount orders, clock, first frame before diagnostics and runtime, optional storage and failures passed");
}
'''


def main():
    directory = Path(__file__).resolve().parent
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--integration-source', type=Path, default=directory.parent/'pxa_integration.cc')
    args = parser.parse_args()
    host = directory.parents[1]/'pxa/src/runtime/pxa_esp_host.c'
    source = FIXTURE.replace('// FONT_LOADER', function(host.read_text(), 'static lv_font_t *load_ui_font('))
    overlay = directory.parents[1]/'pxa/src/ui/pxa_esp_system_overlay.c'
    source = source.replace('// OVERLAY_BIND', function(overlay.read_text(), 'void pxa_esp_system_overlay_bind('))
    source = source.replace('// STARTUP', function(args.integration_source.read_text(), 'extern "C" bool pxa_integration_start('))
    source = source.replace('// RUNTIME', function(host.read_text(), 'static void *thread_main('))
    board = directory.parents[2]/'boards/espp4-a/src/espp4_a_board.cc'
    source = source.replace('// BOARD_STORAGE', function(board.read_text(), 'void Board::PrepareCatalogStorage('))
    with tempfile.TemporaryDirectory(prefix='pxa-startup-') as temp:
        unit = Path(temp)/'startup.cpp'
        unit.write_text(source)
        output = Path(temp)/'startup'
        for runtime_first in (0, 1):
            subprocess.run([os.environ.get('CXX','clang++'), '-std=c++17', '-Wall', '-Wextra', '-Werror',
                            '-fsanitize=address,undefined', '-fno-omit-frame-pointer',
                            f'-DPXA_START_RUNTIME_BEFORE_PXADB={runtime_first}',
                            str(unit), '-o', str(output)], check=True)
            subprocess.run([str(output)], check=True)


if __name__ == '__main__':
    main()

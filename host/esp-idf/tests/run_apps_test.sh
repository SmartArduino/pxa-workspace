#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
set -euo pipefail

if (( $# != 3 )); then
    printf 'Usage: %s LVGL_SOURCE_DIR DESKTOP_LIBLVGL_A BUILD_DIR\n' "$0" >&2
    exit 2
fi

lvgl_source="$1"
lvgl_library="$2"
build_dir="$3"
test_dir="$(cd "$(dirname "$0")" && pwd)"
workspace="$(cd "$test_dir/../../.." && pwd)"
component="$workspace/host/esp-idf/components/pxa_embed"
system="$workspace/deps/pxa-system"
read -r -a desktop_libs <<< "$(pkg-config --libs sdl2 freetype2)"
mkdir -p "$build_dir"
port="$workspace/host/esp-idf/components/pxa_port"
"${CC:-cc}" -std=c11 -Wall -Wextra -Wpedantic -Werror -g \
    -I"$port/include" -I"$system/libpxa/include" \
    "$port/pxa_port.c" "$test_dir/port_test.c" -o "$build_dir/port-test"
"$build_dir/port-test"
"$build_dir/port-test" dynamic

flags=(-std=c11 -Wall -Wextra -Wpedantic -Werror -g
    -DESP_PLATFORM -DLV_KCONFIG_IGNORE
    '-DLV_CONF_KCONFIG_EXTERNAL_INCLUDE="lv_conf.h"' '-DLV_CONF_PATH="lv_conf.h"'
    -I"$system/simulator/desktop" -I"$lvgl_source" -I"$lvgl_source/include"
    -I"$component/include" -I"$workspace/host/esp-idf/components/pxa_port/include"
    -I"$workspace/host/esp-idf/components/pxa/include" -I"$system/libpxa/include"
    -I"$system/system/core/include" -I"$system/system/standard/include"
    -I"$system/system/runtimes/native/include"
    -I"$workspace/host/esp-idf/components/pxa_system_esp/include"
    -I"$system/ui/renderers/lvgl/include"
)
build_and_run() {
    local name="$1"
    shift
    "${CC:-cc}" "${flags[@]}" "$@" "$lvgl_library" "${desktop_libs[@]}" \
        -pthread -lm -o "$build_dir/$name"
    "$build_dir/$name"
}
build_and_run apps-test "$component/apps.c" "$test_dir/apps_test.c"
build_and_run embed-test "$component/embed.c" "$port/pxa_port.c" "$test_dir/embed_test.c"

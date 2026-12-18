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
workspace="$(cd "$(dirname "$0")/../../../../.." && pwd)"
component="$workspace/host/esp-idf/components/pxa_embed"
system="$workspace/deps/pxa-system"
read -r -a desktop_libs <<< "$(pkg-config --libs sdl2 freetype2)"
mkdir -p "$build_dir"

"${CC:-cc}" -std=c11 -Wall -Wextra -Wpedantic -Werror -g \
    -DESP_PLATFORM -DLV_KCONFIG_IGNORE \
    '-DLV_CONF_KCONFIG_EXTERNAL_INCLUDE="lv_conf.h"' '-DLV_CONF_PATH="lv_conf.h"' \
    -I"$system/simulator/desktop" -I"$lvgl_source" -I"$lvgl_source/include" \
    -I"$component/include" -I"$workspace/host/esp-idf/components/pxa_port/include" \
    -I"$workspace/host/esp-idf/components/pxa/include" -I"$system/libpxa/include" \
    -I"$system/system/core/include" -I"$system/system/standard/include" \
    -I"$system/system/runtimes/native/include" \
    "$component/manager.c" "$component/tests/manager_test.c" "$lvgl_library" \
    "${desktop_libs[@]}" -pthread -lm -o "$build_dir/manager-test"
"$build_dir/manager-test"

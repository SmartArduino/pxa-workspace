#!/usr/bin/env bash
set -euo pipefail
tests_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
project_dir="$(cd "$tests_dir/../../../../.." && pwd)"
build_dir="$(mktemp -d "${TMPDIR:-/tmp}/board-performance.XXXXXX")"
trap 'rm -rf -- "$build_dir"' EXIT
for autostart in 0 1; do
"${CC:-cc}" -std=c11 -Wall -Wextra -Werror -g -pthread \
  -DCONFIG_PXADB_AUTOSTART="$autostart" \
  -ffunction-sections -fdata-sections -Wl,--gc-sections \
  -fsanitize=address,undefined -fno-omit-frame-pointer \
  -I"$project_dir/host/esp-idf/components/pxa_port/include" -I"$tests_dir/stubs" -I"$tests_dir/../include" \
  -I"$project_dir/deps/pxa-system/libpxa/include" \
  -I"$project_dir/host/esp-idf/components/pxa_bluetooth/include" \
  -I"$project_dir/host/esp-idf/components/pxa_system_clock/include" \
  -I"$project_dir/deps/pxa-system/system/core/include" \
  -I"$project_dir/deps/pxa-system/system/standard/include" \
  -I"$project_dir/deps/pxa-system/system/runtimes/native/include" \
  -I"$project_dir/deps/pxa-system/ui/reference/lvgl/include" \
  "$tests_dir/performance_test.c" "$tests_dir/../src/board_port.c" \
  -o "$build_dir/performance_test"
"$build_dir/performance_test"
"$build_dir/performance_test" 0
"$build_dir/performance_test" 1
done

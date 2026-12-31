#!/usr/bin/env bash
set -euo pipefail
tests_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
project_dir="$(cd "$tests_dir/../../../.." && pwd)"
test_build="$(mktemp -d "${TMPDIR:-/tmp}/board-common-tests.XXXXXX")"
trap 'rm -rf -- "$test_build"' EXIT
core="$project_dir/deps/pxa-system/system/core"
"${CC:-cc}" -std=c11 -ffunction-sections -fdata-sections -Wall -Wextra -Werror \
    -fsanitize=address,undefined -I"$core/include" \
    -c "$core/src/display.c" -o "$test_build/display.o"
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -Wno-missing-field-initializers \
    -fsanitize=address,undefined -fno-omit-frame-pointer -Wl,--gc-sections \
    -I"$core/include" -I"$tests_dir/../include" \
    "$tests_dir/display_profile_test.cc" "$tests_dir/../src/display_profile.cc" \
    "$test_build/display.o" -o "$test_build/display_profile_test"
"$test_build/display_profile_test"

"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined \
    -I"$tests_dir/display_stubs" -I"$tests_dir/../include" \
    -I"$project_dir/deps/pxa-system/libpxa/include" \
    -I"$project_dir/host/esp-idf/components/pxa/include" \
    "$tests_dir/lvgl_surface_test.cc" -o "$test_build/lvgl_surface_test"
"$test_build/lvgl_surface_test"

"${CXX:-c++}" -std=c++20 -O2 -Wall -Wextra -Werror -Wno-missing-field-initializers \
    -fsanitize=address,undefined -fno-omit-frame-pointer \
    -ffunction-sections -Wl,--gc-sections \
    -I"$tests_dir/../include" -I"$project_dir/host/esp-idf/components/pxa/include" \
    -I"$project_dir/deps/pxa-system/libpxa/include" \
    "$tests_dir/premultiplied_blend_test.cc" -o "$test_build/premultiplied_blend_test"
"$test_build/premultiplied_blend_test"

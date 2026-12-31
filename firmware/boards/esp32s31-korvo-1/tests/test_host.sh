#!/usr/bin/env bash
set -euo pipefail
tests_dir=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
test_build=$(mktemp -d "${TMPDIR:-/tmp}/korvo-touch-tests.XXXXXX")
trap 'rm -rf -- "$test_build"' EXIT
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror \
    -fsanitize=address,undefined -fno-omit-frame-pointer -g \
    -I"$tests_dir/../include" "$tests_dir/touch_state_test.cc" \
    -o "$test_build/touch_state_test"
"$test_build/touch_state_test"
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror \
    -fsanitize=address,undefined -fno-omit-frame-pointer -g \
    -I"$tests_dir/../include" "$tests_dir/camera_buffer_test.cc" \
    -o "$test_build/camera_buffer_test"
"$test_build/camera_buffer_test"
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror \
    -fsanitize=address,undefined -fno-omit-frame-pointer -g \
    -I"$tests_dir/../include" "$tests_dir/frame_damage_test.cc" \
    -o "$test_build/frame_damage_test"
"$test_build/frame_damage_test"

"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror \
    -I"$tests_dir/../include" "$tests_dir/navigation_key_test.cc" \
    -o "$test_build/navigation_key_test"
"$test_build/navigation_key_test"

project_dir=$(cd "$tests_dir/../../../.." && pwd)
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -Wno-missing-field-initializers \
    -Wno-unused-parameter -fsanitize=address,undefined -fno-omit-frame-pointer -g \
    -ffunction-sections -Wl,--gc-sections \
    -I"$tests_dir/surface_stubs" -I"$tests_dir/../include" \
    -I"$project_dir/firmware/components/pxa_board_common/include" \
    -I"$project_dir/host/esp-idf/components/pxa/include" \
    -I"$project_dir/deps/pxa-system/libpxa/include" \
    "$tests_dir/pxa_surface_test.cc" -o "$test_build/pxa_surface_test"
"$test_build/pxa_surface_test"

python3 "$tests_dir/test_ui_linker_layout.py"

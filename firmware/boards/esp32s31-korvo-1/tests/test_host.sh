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

python3 "$tests_dir/test_ui_linker_layout.py"

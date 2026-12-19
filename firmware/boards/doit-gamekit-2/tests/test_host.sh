#!/usr/bin/env bash
set -euo pipefail
test_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
project_dir="$(cd "$test_dir/../../../.." && pwd)"
test_build="${PXA_TEST_OUTPUT:-$project_dir/local/artifacts/doit-gamekit-2/$(date +%Y%m%d-%H%M%S)}"
mkdir -p "$test_build"
for test in input touch wire gain surface; do
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -g \
    -fsanitize=address,undefined -fno-omit-frame-pointer \
    -I"$test_dir/../include" -I"$project_dir/firmware/components/pxa_board_common/include" \
    -I"$project_dir/host/esp-idf/components/pxa/include" -I"$project_dir/deps/pxa-system/libpxa/include" \
    "$test_dir/${test}_test.cc" -o "$test_build/${test}_test"
"$test_build/${test}_test"
done
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -g \
    -fsanitize=address,undefined -fno-omit-frame-pointer \
    -I"$test_dir/battery_stubs" -I"$test_dir/../include" \
    "$test_dir/battery_test.cc" "$test_dir/../src/doit_gamekit_2_battery.cc" \
    -o "$test_build/battery_test"
"$test_build/battery_test"
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -g \
    -fsanitize=address,undefined -fno-omit-frame-pointer \
    -I"$test_dir/panel_stubs" -I"$test_dir/../include" \
    -I"$project_dir/firmware/components/pxa_board_common/include" \
    "$test_dir/panel_test.cc" "$test_dir/../src/doit_gamekit_2_panel.cc" \
    -o "$test_build/panel_test"
"$test_build/panel_test"
for preference in wifi volume; do
    python3 "$project_dir/host/esp-idf/components/pxa_product/tests/test_${preference}_preferences.py" \
        --board-source "$test_dir/../src/doit_gamekit_2_board.cc"
done
PXA_TEST_OUTPUT="$test_build/interaction" python3 "$test_dir/test_interaction.py"
echo "DOIT GameKit 2 input, touch, native portrait wire, LCD recovery, gain and battery tests passed"

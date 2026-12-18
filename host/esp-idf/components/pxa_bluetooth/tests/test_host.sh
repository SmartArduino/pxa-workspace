#!/usr/bin/env bash
set -euo pipefail
dir=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$dir/../../../../.." && pwd)
out=${1:-"$root/local/artifacts/bluetooth/$(date +%Y%m%d-%H%M%S)"}
mkdir -p "$out"
"${CC:-cc}" -std=c11 -g -Wall -Wextra -Werror -fsanitize=address,undefined \
    -fno-omit-frame-pointer -DCONFIG_IDF_TARGET_ESP32S3=1 -DCONFIG_BT_CONTROLLER_ENABLED=1 -DCONFIG_BT_NIMBLE_ENABLED=1 \
    -DCONFIG_BT_NIMBLE_ROLE_OBSERVER=1 -I"$dir/stubs" -I"$dir/../../pxa/tests/esp_stubs" \
    -I"$dir/.." -I"$dir/../include" -I"$root/deps/pxa-system/system/core/include" \
    "$dir/service_test.c" "$dir/../service.c" "$root/deps/pxa-system/system/core/src/types.c" \
    -o "$out/service_test"
"$out/service_test"
"${CC:-cc}" -std=c11 -g -Wall -Wextra -Werror -fsanitize=address,undefined \
    -fno-omit-frame-pointer -DCONFIG_IDF_TARGET_ESP32S3=1 -DCONFIG_BT_CONTROLLER_ENABLED=1 -DCONFIG_BT_NIMBLE_ENABLED=1 \
    -DCONFIG_BT_NIMBLE_ROLE_OBSERVER=1 -I"$dir/stubs" -I"$dir/../../pxa/tests/esp_stubs" \
    -I"$dir/.." -I"$dir/../include" -I"$root/deps/pxa-system/system/core/include" \
    -I"$root/deps/pxa-system/libpxa/include" \
    "$dir/hid_gamepad_test.c" "$dir/../hid_gamepad.c" "$dir/../hogp.c" -o "$out/hid_gamepad_test"
"$out/hid_gamepad_test"

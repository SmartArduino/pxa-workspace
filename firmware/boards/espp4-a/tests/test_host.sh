#!/usr/bin/env bash
set -euo pipefail
tests="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
root="$(cd "$tests/../../../.." && pwd)"
out="${PXA_TEST_OUTPUT:-$root/local/artifacts/espp4-a/$(date +%Y%m%d-%H%M%S)}"
mkdir -p "$out"
src="$tests/../src"
host="$root/host/esp-idf/components"
accel="$host/pxa_render_accel"
flags=(-Wall -Wextra -Werror -g -fsanitize=address,undefined -fno-omit-frame-pointer)
common=(-I"$root/firmware/components/pxa_board_common/include")
core=(-I"$root/deps/pxa-system/libpxa/include")

run_cpp_test() {
    local name=$1
    shift
    "${CXX:-c++}" -std=c++20 "${flags[@]}" -I"$tests/../include" \
        "$tests/${name}_test.cc" "$@" -o "$out/${name}_test"
    "$out/${name}_test"
}

# Run the same C pixel primitives used by the firmware.
"${CC:-cc}" -std=c11 "${flags[@]}" -I"$accel/include" -c "$accel/pixels.c" -o "$out/pixels.o"
pixels=(-I"$accel/include" "$src/pixels.cc" "$out/pixels.o")
run_cpp_test surface "${common[@]}" "${core[@]}" -I"$host/pxa/include" "$src/surface.cc" "${pixels[@]}"
run_cpp_test pixels "${pixels[@]}"
run_cpp_test ppa_rows
run_cpp_test scanout "${common[@]}"
run_cpp_test rotation "${common[@]}" "${core[@]}" -I"$tests/rotation_stubs" "$src/rotation.cc"
run_cpp_test touch -I"$host/pxadb/include"
run_cpp_test sdio -pthread -I"$tests/sdio_stubs" "$src/sdio.cc"
run_cpp_test sd -I"$tests/sdio_stubs" "$src/sd.cc"
"${CC:-cc}" -std=c11 "${flags[@]}" -I"$root/firmware/cmake" -I"$host/pxa/tests/esp_stubs" \
    "$tests/fatfs_linkmap_test.c" -o "$out/fatfs_linkmap_test"
"$out/fatfs_linkmap_test"

run_cpp_test camera_buffers -I"$src/carrier"
run_cpp_test camera_geometry -I"$src/carrier"
PXA_TEST_ARTIFACTS="$out/camera" python3 "$tests/test_camera_preview_image.py"
run_cpp_test usb_download_trigger -I"$src/carrier"
python3 "$tests/test_usb_restart.py"
python3 "$tests/test_usb_esptool.py"
python3 "$host/pxa_product/tests/test_storage_startup.py"
PXA_TEST_ARTIFACTS="$out/interaction" python3 "$host/pxa/tests/test_board_interaction.py"

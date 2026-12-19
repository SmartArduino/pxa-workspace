#!/usr/bin/env bash
set -euo pipefail
tests="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
root="$(cd "$tests/../../../.." && pwd)"
out="$(mktemp -d)"
trap 'rm -rf -- "$out"' EXIT
"${CXX:-c++}" -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined \
  -I"$root/deps/pxa-system/libpxa/include" -I"$root/host/esp-idf/components/pxa/include" \
  -I"$root/firmware/components/pxa_board_common/include" -I"$tests/../include" \
  "$tests/surface_test.cc" -o "$out/surface"
"$out/surface"

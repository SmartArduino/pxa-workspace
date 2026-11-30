#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
set -euo pipefail

if [[ $# -ne 2 ]]; then
    printf 'Usage: %s <artifact-directory> <peanut-gb.esp32-p4.pxn>\n' "${0##*/}" >&2
    exit 2
fi
: "${PXA_SIGNING_KEY:?Select the publisher key configured for the firmware probe}"

extension="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
workspace="$(cd -- "$extension/../.." && pwd)"
output="$(realpath -m -- "$1")"
image="$(realpath -- "$2")"
app_id=pxa-native-emulator-probe
mkdir -p "$output"
source_root="$(mktemp -d "$output/probe-source.XXXXXX")"
cp -R "$extension/apps/$app_id" "$source_root/"
app="$source_root/$app_id"
mkdir -p "$app/assets"
cp -- "$image" "$app/assets/peanut-gb.esp32-p4.pxn"
cp -- "$app/vendor/peanut-gb/LICENSE" "$app/assets/peanut-gb-MIT.txt"

export PXA_BUILD_CACHE_DIR="$output/guest-cache"
export TMPDIR="$output"
exec "$workspace/tools/app.sh" build "$app_id" --board espp4-a --target esp32p4 \
    --source-root "$source_root" --output "$output/packages" --aot-only

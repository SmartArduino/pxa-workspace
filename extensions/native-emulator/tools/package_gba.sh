#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Stage one pxa-gba release project for the SDK's target-package workflow.
set -euo pipefail

if [[ $# -lt 1 || $# -gt 2 || ( $# == 2 && ! -s "${2:-}" ) ]]; then
    printf 'Usage: %s <artifact-directory> [gba.esp32-p4.pxn]\n' "${0##*/}" >&2
    exit 2
fi

extension="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
workspace="$(cd -- "$extension/../.." && pwd)"
output="$(realpath -m -- "$1")"
apps="${PXA_APPS_SOURCE_ROOT:-$workspace/local/pxa-apps}"
mkdir -p "$output"

source_root="$(mktemp -d "$output/gba-source.XXXXXX")"
app="$source_root/gba-emulator"
tar --exclude=.pxa --exclude=dist -C "$apps" -cf - \
    gba-emulator common/emulator common/rom common/controls common/pxa_landscape.h |
    tar -C "$source_root" -xf -
cp "$extension/include/pxa_native_gba.h" "$app/"

if [[ $# == 2 ]]; then
    # Each SDK target uses its own complete resource set when one exists.
    p4_assets="$app/assets-esp32p4"
    mkdir -- "$p4_assets"
    cp -R "$app/assets/." "$p4_assets/"
    cp -- "$2" "$p4_assets/gba.esp32-p4.pxn"
    cp "$extension/vendor/skyemu/LICENSE" "$p4_assets/SkyEmu-MIT.txt"
    cp "$extension/vendor/skyemu/LICENSE.BIOS" "$p4_assets/Cult-of-GBA-BIOS-MIT.txt"
fi

printf '%s\n' "$app"

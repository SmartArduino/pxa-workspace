#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
set -euo pipefail

if [[ $# -lt 3 || $# -gt 4 ]]; then
    printf 'Usage: %s <board> <static|dynamic> <artifact-directory> [gba.esp32-p4.pxn]\n' "${0##*/}" >&2
    exit 2
fi
: "${PXA_SIGNING_KEY:?Select the publisher key configured in the native GBA firmware}"
board="$1"
mode="$2"
case "$board" in
    espp4-a) target=esp32p4 ;;
    esp-mosaico|doit-gamekit-2) target=esp32s31 ;;
    *) printf 'Unsupported board: %s\n' "$board" >&2; exit 2 ;;
esac
case "$mode" in
    static) [[ $# == 3 ]] || exit 2; native_mode=1 ;;
    dynamic) [[ $# == 4 && "$target" == esp32p4 && -f "$4" ]] || exit 2; native_mode=2 ;;
    *) printf 'Unsupported native mode: %s\n' "$mode" >&2; exit 2 ;;
esac

extension="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
workspace="$(cd -- "$extension/../.." && pwd)"
output="$(realpath -m -- "$3")"
apps="${PXA_APPS_SOURCE_ROOT:-$workspace/local/pxa-apps}"
mkdir -p "$output"
source_root="$(mktemp -d "$output/gba-source.XXXXXX")"
app="$source_root/gba-emulator"
mkdir -p "$source_root/common"
cp -R "$apps/common/emulator" "$apps/common/rom" "$apps/common/controls" "$source_root/common/"
cp "$apps/common/pxa_landscape.h" "$source_root/common/"
cp -R "$apps/gba-emulator" "$app"
if [[ "$mode" == dynamic ]]; then
    cp -- "$4" "$app/assets/gba.esp32-p4.pxn"
    cp "$extension/vendor/skyemu/LICENSE" "$app/assets/SkyEmu-MIT.txt"
    cp "$extension/vendor/skyemu/LICENSE.BIOS" "$app/assets/Cult-of-GBA-BIOS-MIT.txt"
fi

python3 - "$app/package.json" "$mode" <<'PY'
import json
from pathlib import Path
import sys
p = Path(sys.argv[1])
data = json.loads(p.read_text())
data.update(id="pxa-gba-native", name=f"GBA Emulator ({sys.argv[2]})", description="GBA frontend for an approved native firmware backend")
data["build"]["linear_memory"]["maximum_bytes"] = 4 * 1024 * 1024
p.write_text(json.dumps(data, ensure_ascii=False, indent=2) + "\n")
messages = p.parent / "i18n/messages.yaml"
text = messages.read_text()
if not text.startswith("namespace: app.pxa-gba\n"):
    raise SystemExit("Unexpected GBA i18n namespace")
messages.write_text(text.replace("namespace: app.pxa-gba\n", "namespace: app.pxa-gba-native\n", 1))
PY
export PXA_GBA_NATIVE_INCLUDE="$extension/include"
export PXA_GBA_NATIVE_MODE="$native_mode"
export PXA_BUILD_CACHE_DIR="$output/guest-cache"
mkdir -p "$output/tmp"
export TMPDIR="$output/tmp"
exec "$workspace/tools/app.sh" build gba-emulator --board "$board" --target "$target" \
    --source-root "$source_root" --output "$output/packages" --aot-only

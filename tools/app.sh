#!/usr/bin/env bash
set -euo pipefail

usage() {
  cat <<'EOF'
Usage: tools/app.sh build <app-id> [--board <board>] [--target <target>[,<target>...]]
                           [--source-root <root>] [--output <dir>] [--aot-only] [--allow-universal]

Build a signed .pxa without configuring firmware. Without --source-root, the
App is resolved from local/apps.toml, which is intentionally ignored by Git.

Targets (comma separated, or 'all'):
  esp32s3    Xtensa ESP32-S3 AOT            artifacts/main.esp32-s3.aot
  esp32s31   RISC-V32 ILP32F ESP32-S31 AOT  artifacts/main.esp32-s31.aot
  esp32p4    RISC-V32 ILP32F ESP32-P4 AOT   artifacts/main.esp32-p4.aot
  simulator  x86_64 AOT                     artifacts/main.linux-x86_64.aot
  wasm       Portable WASM-only Package       artifacts/main.wasm

Aliases: xtensa -> esp32s3; riscv32, riscv32-ilp32f -> esp32s31;
         x86, x86_64, linux-x86_64 -> simulator.
'all' expands to wasm,x86,esp32s3,esp32s31,esp32p4.

Native packages default to AOT only. Multiple targets produce separate signed
packages under <output>/<target>/. Wasm is a separate portable package.
--aot-only skips the portable package when selecting multiple targets.
--allow-universal explicitly requests one combined container instead.

Default target: PXA_BOARD_TARGET from firmware/boards/<board>/board.cmake.
An explicit --target overrides it; 'all' puts the board's architecture first.
Default output: local/app-output/<board> (container: pxa-<app-id>.pxa).
EOF
}

if [[ $# -lt 2 || "$1" != "build" ]]; then
  usage >&2
  exit 2
fi

app_id="$2"
shift 2
board="${PXA_BOARD:-pai-touch}"
target_spec=""
source_root="${PXA_APP_SOURCE_ROOT:-}"
output_root=""
aot_only=0
universal=0
while [[ $# -gt 0 ]]; do
  case "$1" in
    --board) board="$2"; shift 2 ;;
    --target) target_spec="$2"; shift 2 ;;
    --source-root) source_root="$2"; shift 2 ;;
    --output) output_root="$2"; shift 2 ;;
    --aot-only) aot_only=1; shift ;;
    --allow-universal) universal=1; shift ;;
    *) usage >&2; exit 2 ;;
  esac
done

script_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
project_root="$(cd "$script_dir/.." && pwd)"
export PXA_BUILD_CACHE_DIR="${PXA_BUILD_CACHE_DIR:-$project_root/local/app-build-cache}"
catalog="$project_root/local/apps.toml"
if [[ -z "$source_root" && -f "$catalog" ]]; then
  source_root="$("${PYTHON:-python3}" - "$catalog" "$app_id" <<'PYTHON'
import sys
try:
    import tomllib
except ModuleNotFoundError as error:
    raise SystemExit("Python 3.11+ is required to read local/apps.toml") from error

with open(sys.argv[1], "rb") as source:
    catalog = tomllib.load(source)
entry = catalog.get("apps", {}).get(sys.argv[2], {})
value = entry.get("source_root") if isinstance(entry, dict) else None
if isinstance(value, str) and value:
    print(value)
PYTHON
)"
fi
if [[ -z "$source_root" ]]; then
  if [[ -f "$project_root/local/pxa-apps/$app_id/package.json" ]]; then
    source_root="$project_root/local/pxa-apps"
  else
    echo "No source root for '$app_id'. Clone local/pxa-apps, use --source-root, or configure local/apps.toml." >&2
    exit 2
  fi
fi
if [[ -z "$output_root" ]]; then
  output_root="$project_root/local/app-output/$board"
fi

targets=()
wasm_only=0
requested_wasm=0
board_target="$(cmake --log-level=ERROR \
  "-DPXA_BOARD_METADATA=$project_root/firmware/boards/$board/board.cmake" \
  -P "$script_dir/board-target.cmake")"
if [[ -n "$target_spec" ]]; then
  IFS=',' read -r -a raw_targets <<< "$target_spec"
  for raw_target in "${raw_targets[@]}"; do
    [[ -n "$raw_target" ]] || continue
    case "$raw_target" in
      all)
        targets+=(esp32s3 esp32s31 esp32p4 simulator)
        requested_wasm=1
        ;;
      wasm) requested_wasm=1 ;;
      esp32s3|xtensa) targets+=(esp32s3) ;;
      esp32s31|esp32-s31|riscv32|riscv32-ilp32f) targets+=(esp32s31) ;;
      esp32p4|esp32-p4) targets+=(esp32p4) ;;
      simulator|x86|x86_64|linux-x86_64) targets+=(simulator) ;;
      *)
        echo "Unsupported PXA package target: $raw_target" >&2
        usage >&2
        exit 2
        ;;
    esac
  done
fi

if [[ ${#targets[@]} -gt 0 ]]; then
  unique_targets=()
  for candidate in "${targets[@]}"; do
    duplicate=0
    for existing in "${unique_targets[@]}"; do
      if [[ "$existing" == "$candidate" ]]; then
        duplicate=1
        break
      fi
    done
    if [[ "$duplicate" -eq 0 ]]; then
      unique_targets+=("$candidate")
    fi
  done
  targets=("${unique_targets[@]}")
elif [[ "$requested_wasm" -eq 1 ]]; then
  wasm_only=1
  targets=("$board_target")
else
  targets=("$board_target")
fi
if [[ -n "$board_target" && ${#targets[@]} -gt 1 &&
      " ${targets[*]} " == *" $board_target "* && "${targets[0]}" != "$board_target" ]]; then
  reordered=()
  for candidate in "${targets[@]}"; do
    [[ "$candidate" == "$board_target" ]] || reordered+=("$candidate")
  done
  targets=("$board_target" "${reordered[@]}")
fi
primary_target="${targets[0]}"
export PXA_ALLOW_UNIVERSAL="$universal"
if (( !universal )); then unset PXA_EXTRA_AOT_DIR; fi
if (( !universal && !wasm_only )); then
  variants=("${targets[@]}")
  if (( requested_wasm && !aot_only )); then variants+=(wasm); fi
  if (( ${#variants[@]} > 1 )); then
    if [[ -n "${PXA_CONTAINER_OUTPUT:-}" || -n "${PXA_PROVENANCE_OUTPUT:-}" ]]; then
      echo "Use --output <directory> for separate target packages." >&2
      exit 2
    fi
    for target in "${variants[@]}"; do
      "$script_dir/app.sh" build "$app_id" --board "$board" --target "$target" \
        --source-root "$source_root" --output "$output_root/$target"
    done
    exit 0
  fi
  aot_only=1
fi
memory_targets=("${targets[@]}")
if (( wasm_only )); then
  memory_targets=(wasm)
elif [[ "$requested_wasm" -eq 1 && "$aot_only" -eq 0 ]]; then
  memory_targets+=(wasm)
fi
export PXA_PACKAGE_MEMORY_TARGETS="$(IFS=,; echo "${memory_targets[*]}")"

if [[ "$requested_wasm" -eq 1 && ${#targets[@]} -gt 1 ]]; then
  echo "Building architectures: wasm, ${targets[*]}" >&2
fi
if (( wasm_only )); then
  if [[ "$aot_only" -eq 1 ]]; then
    echo "--aot-only cannot be used with --target wasm." >&2
    exit 2
  fi
  export PXA_PACKAGE_ARTIFACT_MODE=wasm
elif [[ "$aot_only" -eq 1 ]]; then
  export PXA_PACKAGE_ARTIFACT_MODE=aot
fi

if [[ ${#targets[@]} -eq 1 ]]; then
  PXA_APP_SOURCE_ROOT="$source_root" \
  PXA_PACKAGE_TARGET="$primary_target" \
  "$script_dir/pxa/package_app.sh" "$app_id" "$output_root" "$board"
else
  work_dir="$(mktemp -d "${TMPDIR:-/tmp}/pxa-$app_id-arch.XXXXXX")"
  trap 'rm -rf "$work_dir"' EXIT
  # All architectures consume the same Wasm. The package tool locks and
  # incrementally rebuilds this cache when sources or CMake options change.
  export PXA_BUILD_CACHE_DIR="${PXA_BUILD_CACHE_DIR:-$work_dir/wasm-cache}"
  extra_aot_dir="$work_dir/extra-aot"
  mkdir -p "$extra_aot_dir"

  for target in "${targets[@]:1}"; do
    extra_root="$work_dir/out-$target"
    extra_output="$extra_root/pxa-$app_id"
    mkdir -p "$extra_root"
    echo "Building '$app_id' for $target..." >&2
    PXA_APP_SOURCE_ROOT="$source_root" \
    PXA_PACKAGE_TARGET="$target" \
    PXA_PACKAGE_OUTPUT_ROOT="$extra_root" \
    PXA_CONTAINER_OUTPUT="$work_dir/$app_id-$target.pxa" \
    PXA_PROVENANCE_OUTPUT="$work_dir/$app_id-$target.provenance.json" \
    "$script_dir/pxa/package_app.sh" "$app_id" "$extra_root" "$board"
    for artifact in "$extra_output"/artifacts/*.aot; do
      [[ -f "$artifact" ]] || continue
      cp "$artifact" "$extra_aot_dir/"
    done
  done

  echo "Building '$app_id' for $primary_target (primary)..." >&2
  PXA_APP_SOURCE_ROOT="$source_root" \
  PXA_PACKAGE_TARGET="$primary_target" \
  PXA_EXTRA_AOT_DIR="$extra_aot_dir" \
  "$script_dir/pxa/package_app.sh" "$app_id" "$output_root" "$board"
fi

package_dir="$output_root/pxa-$app_id"
if [[ -d "$package_dir/artifacts" ]]; then
  echo "Architecture artifacts in $package_dir/artifacts:" >&2
  (cd "$package_dir/artifacts" && ls -1) >&2
fi

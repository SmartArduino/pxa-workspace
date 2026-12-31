#!/usr/bin/env bash
set -euo pipefail

usage() {
  cat <<'EOF'
Usage: tools/firmware.sh <board> <idf.py action> [--profile balanced|low-memory|performance] [action arguments...]

The active IDF environment selects build/firmware/idf-<major.minor>/<board>/.
Non-default profiles must be supplied by the board and build under profiles/<profile>/<board>/.
`--port`/`-p`, `--baud`/`-b` and `-D` CMake definitions may appear after the
action and are forwarded as idf.py global options. Set IDF_PY to use another
idf.py executable.
On ESP32-P4 and ESP32-S31, the default H.264 decoder uses local/esp_openh264
or the configured PXA_ESP_OPENH264_DIR. Pass -DPXA_H264_DECODER=generic to
use the source decoder, or -DPXA_H264_DECODER=auto to restore the default.

Examples:
  tools/firmware.sh pai-touch build
  tools/firmware.sh pai-touch flash --port /dev/ttyACM0 --baud 406800
  tools/firmware.sh pai-touch monitor --port /dev/ttyACM0 --baud 115200
EOF
}

if [[ $# -lt 2 ]]; then
  usage >&2
  exit 2
fi

board="$1"
action="$2"
shift 2
script_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
project_root="$(cd "$script_dir/.." && pwd)"
firmware_dir="$project_root/firmware"
board_dir="$firmware_dir/boards/$board"
# ESP-IDF export.sh sets ESP_IDF_VERSION to major.minor. An explicit build
# root is also used by release builds and remains under caller control.
idf_series="${ESP_IDF_VERSION:-}"
build_root="${PXA_FIRMWARE_BUILD_ROOT:-$project_root/build/firmware${idf_series:+/idf-$idf_series}}"
profile=balanced
idf_py="${IDF_PY:-idf.py}"

if [[ ! "$board" =~ ^[a-z][a-z0-9-]*$ || ! -f "$board_dir/board.cmake" ]]; then
  echo "Unknown board profile: $board" >&2
  exit 2
fi

global_args=()
action_args=()
flash_port="${ESPPORT:-}"
while [[ $# -gt 0 ]]; do
  case "$1" in
    --profile)
      [[ $# -ge 2 ]] || { echo "Missing value for --profile" >&2; exit 2; }
      profile="$2"
      shift 2
      ;;
    --profile=*)
      profile="${1#*=}"
      shift
      ;;
    -D)
      [[ $# -ge 2 ]] || { echo "Missing value for -D" >&2; exit 2; }
      global_args+=("$1" "$2")
      shift 2
      ;;
    -D*)
      global_args+=("$1")
      shift
      ;;
    --port|-p|--baud|-b)
      [[ $# -ge 2 ]] || {
        echo "Missing value for $1" >&2
        exit 2
      }
      global_args+=("$1" "$2")
      if [[ "$1" == --port || "$1" == -p ]]; then flash_port="$2"; fi
      shift 2
      ;;
    --port=*|--baud=*)
      global_args+=("${1%%=*}" "${1#*=}")
      if [[ "$1" == --port=* ]]; then flash_port="${1#*=}"; fi
      shift
      ;;
    *)
      action_args+=("$1")
      shift
      ;;
  esac
done

case "$profile" in
  balanced) ;;
  low-memory|performance)
    if [[ ! -f "$board_dir/tuning/$profile.defaults" ]]; then
      echo "Board $board has no $profile tuning profile" >&2
      exit 2
    fi
    build_root="$build_root/profiles/$profile"
    ;;
  *) echo "Unknown tuning profile: $profile" >&2; exit 2 ;;
esac
for arg in "${global_args[@]}"; do
  if [[ "${arg#-D}" == PXA_BOARD_PROFILE[=:]* ]]; then
    echo "Select a resource profile with --profile so sdkconfig stays isolated" >&2
    exit 2
  fi
done
build_dir="$(realpath -m -- "$build_root/$board")"

# Pin USB runtime PM before waiting for the shared build lock. The guard never
# opens CDC and follows resets at the same physical USB port.
case "$action" in
  flash|app-flash|bootloader-flash|partition-table-flash)
    policy="$(cmake --log-level=ERROR "-DPXA_BOARD_METADATA=$board_dir/board.cmake" \
      -P "$script_dir/boards/flash.cmake")"
    read -r keep_awake flash_baud <<< "$policy"
    if [[ -n "$flash_baud" ]]; then export ESPBAUD="${ESPBAUD:-$flash_baud}"; fi
    if [[ "$keep_awake" == 1 && -n "$flash_port" && "${PXA_USB_GUARD_ACTIVE:-}" != 1 ]]; then
      exec python3 "$script_dir/usb_keep_awake.py" --port "$flash_port" -- \
        "$script_dir/firmware.sh" "$board" "$action" --profile "$profile" "${global_args[@]}" "${action_args[@]}"
    fi
    ;;
esac

# Recent releases can appear in the official API before the storage index.
# Honor an explicitly configured wrapper, including for custom registries.
export IDF_COMPONENT_WRAPPER="${IDF_COMPONENT_WRAPPER:-$script_dir/idf_component_registry.py}"

# Board build trees are independent, but ESP-IDF's managed_components directory
# is shared. Serialize configuration/build actions so one board cannot replace
# another board's dependencies while its compiler is reading them.
if [[ "$action" != monitor ]]; then
  mkdir -p "$project_root/.pxa"
  exec 9>"$project_root/.pxa/firmware-build.lock"
  flock 9
fi

# A different board can replace shared managed components while this board's
# Ninja cache still names the old files. Refresh the graph on board switches,
# under the same lock; repeated builds of one board keep the fast path.
dependency_state="$project_root/.pxa/firmware-components-board"
graph="$board${idf_series:+@$idf_series}${IDF_PATH:+:$IDF_PATH}"
if [[ "$profile" != balanced ]]; then graph+=":$profile"; fi
case "$action" in
  monitor|clean|fullclean|erase-flash) ;;
  *)
    previous_graph=""
    [[ ! -f "$dependency_state" ]] || previous_graph="$(cat "$dependency_state")"
    if [[ "$previous_graph" != "$graph" || "$action" == reconfigure ]]; then
      "$idf_py" -C "$firmware_dir" -B "$build_dir" \
        -DPXA_BOARD="$board" -DPXA_BOARD_PROFILE="$profile" "${global_args[@]}" reconfigure
      printf '%s\n' "$graph" > "$dependency_state.tmp"
      mv "$dependency_state.tmp" "$dependency_state"
      [[ "$action" != reconfigure ]] || exit 0
    fi
    ;;
esac

exec "$idf_py" -C "$firmware_dir" -B "$build_dir" \
  -DPXA_BOARD="$board" -DPXA_BOARD_PROFILE="$profile" "${global_args[@]}" "$action" "${action_args[@]}"

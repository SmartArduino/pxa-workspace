#!/usr/bin/env bash
set -euo pipefail
tools="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
if [[ "${1:-}" == benchmark ]]; then
  shift
  exec python3 "$tools/boards/benchmark.py" "$@"
fi
exec python3 "$tools/boards/cli.py" "$@"

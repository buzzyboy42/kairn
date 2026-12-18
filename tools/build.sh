#!/usr/bin/env bash
# Configure (first run) and build Kairn. Usage: tools/build.sh [Debug|RelWithDebInfo|Release]
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
export PATH="$ROOT/.tools/venv/bin:$PATH"
TYPE="${1:-RelWithDebInfo}"
if [ ! -f "$ROOT/build/build.ninja" ]; then
  cmake -S "$ROOT" -B "$ROOT/build" -G Ninja -DCMAKE_BUILD_TYPE="$TYPE"
fi
cmake --build "$ROOT/build"

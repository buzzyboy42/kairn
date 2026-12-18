#!/usr/bin/env bash
# Run the engine. Usage: tools/run.sh [project_dir] [extra args...]
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
# A downloaded engine (tools/release.sh) has bin/kairn and no build step; the repo builds to build/kairn.
if [ -f "$ROOT/.kairn-sdk" ]; then KAIRN="$ROOT/bin/kairn"; else KAIRN="$ROOT/build/kairn"; fi
PROJECT="${1:-$ROOT/projects/sandbox}"; shift || true
exec "$KAIRN" --project "$PROJECT" "$@"

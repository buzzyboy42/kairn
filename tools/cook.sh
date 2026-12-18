#!/usr/bin/env bash
# Build every cooked file a project needs (shaders, models, textures, terrain heights) and quit. The engine also
# cooks on demand, so this is only needed ahead of a timed start or a package. Usage: tools/cook.sh [project_dir]
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
# A downloaded engine (tools/release.sh) has bin/kairn and no build step; the repo builds to build/kairn.
if [ -f "$ROOT/.kairn-sdk" ]; then KAIRN="$ROOT/bin/kairn"; else KAIRN="$ROOT/build/kairn"; fi
PROJECT="${1:-$ROOT/projects/sandbox}"
exec "$KAIRN" --project "$PROJECT" --cook

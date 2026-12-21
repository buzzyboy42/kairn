#!/usr/bin/env bash
# Collect the full licence texts of every bundled library into one file for binary releases.
# Usage: tools/notices.sh <out-file>
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="${1:?usage: tools/notices.sh <out-file>}"
{
  cat "$ROOT/NOTICE"; echo
  echo "Kairn is licensed under the Apache License, Version 2.0:"; echo; cat "$ROOT/LICENSE"; echo
  echo "Kairn includes the following third-party software."
  for d in "$ROOT"/third_party/*/; do
    n=$(basename "$d")
    # Every licence file (DXC has three: LLVM for dxcompiler.dll, Microsoft's for dxil.dll, MIT).
    fs=$(find "$d" -maxdepth 1 -type f \( -iname 'license*' -o -iname 'licence*' -o -iname 'copying*' \) | sort)
    [ -z "$fs" ] && [ "$n" = steamaudio ] && fs="$ROOT/tools/licenses/steamaudio-LICENSE.txt"
    echo; echo "================================================================"; echo "$n"; echo "================================================================"
    if [ -n "$fs" ]; then for f in $fs; do cat "$f"; echo; done; else echo "(licence file missing: see THIRD_PARTY_NOTICES.md)"; fi
  done
  echo; echo "================================================================"; echo "Lato fonts"; echo "================================================================"
  cat "$ROOT/data/fonts/OFL.txt"
} > "$OUT"
echo "wrote $OUT"

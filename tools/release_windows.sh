#!/usr/bin/env bash
# Build the downloadable engine for Windows from an existing build (docs/shipping.md, "Releasing Kairn"). Runs in Git
# Bash; the Windows workflow (.github/workflows/windows.yml) calls it after building.
#   dist/Kairn-<version>-windows/      bin/kairn.exe + DLLs (Steam Audio, DXC), slang/ (shader compiler), data/,
#                                      shaders/, projects/, docs/, tools/, the licences and NOTICE; .kairn-sdk marks it
#   dist/Kairn-<version>-windows.zip   the same, zipped
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
VERSION="$(sed -nE 's/^project\(Kairn VERSION ([0-9.]+).*/\1/p' "$ROOT/CMakeLists.txt")"
NAME="Kairn-$VERSION-windows"
OUT="$ROOT/dist"
D="$OUT/$NAME"
TP="$ROOT/third_party"
PY="$ROOT/.tools/venv/Scripts/python.exe"
[ -f "$ROOT/build/kairn.exe" ] || { echo "build/kairn.exe is missing: build first" >&2; exit 1; }

echo "== assemble $D"
rm -rf "$D" "$OUT/$NAME.zip"
mkdir -p "$D/bin" "$D/slang/bin" "$D/tools"
cp "$ROOT"/build/{kairn.exe,phonon.dll,dxcompiler.dll,dxil.dll} "$D/bin/"
# The shader compiler and the DLLs it loads (not the LLVM backend, gfx or the language server).
cp "$TP/slang/bin/slangc.exe" "$D/slang/bin/"
for f in "$TP"/slang/bin/*.dll; do
  case "$(basename "$f")" in slang-llvm*|gfx*|slang-rt*) ;; *) cp "$f" "$D/slang/bin/" ;; esac
done
cp -R "$ROOT/data" "$ROOT/shaders" "$ROOT/docs" "$D/"
# Only the projects in git: anything else in projects/ is someone's own (or private) work and never ships.
mkdir -p "$D/projects"
for p in $(git -C "$ROOT" ls-files projects | cut -d/ -f2 | sort -u); do
  cp -R "$ROOT/projects/$p" "$D/projects/"
  rm -rf "$D/projects/$p/saves"
done
cp "$ROOT"/tools/{run.sh,cook.sh,mcp_call.py,notices.sh} "$D/tools/"
cp "$ROOT"/{README.md,LICENSE,NOTICE,THIRD_PARTY_NOTICES.md,CHANGELOG.md,CLAUDE.md,AGENTS.md,.mcp.json} "$D/"
"$ROOT/tools/notices.sh" "$D/THIRD_PARTY_LICENSES.txt" > /dev/null
echo "$VERSION" > "$D/.kairn-sdk"
cat > "$D/START_HERE.md" <<EOF
# Kairn $VERSION for Windows

Kairn is an open-world game engine you build with Claude (or another AI) through MCP. Docs: https://buzzcloud.win/kairn/

Needs 64-bit Windows 10 or 11 and a GPU with Direct3D 12 (feature level 12.0, shader model 6.0): any GeForce GTX 900
or newer, Radeon RX 400 or newer, or Intel Arc / Iris Xe. Nothing else to install. In PowerShell or Command Prompt, in
this folder:

    bin\\kairn.exe --project projects\\sandbox      # the sample project; MCP on http://127.0.0.1:7777/mcp
    bin\\kairn.exe --project projects\\openworld    # the open-world test project

To start your own game, copy projects\\sandbox to projects\\mygame and run that. Then open Claude Code (or Codex) in
this folder: .mcp.json connects it to the running engine, and CLAUDE.md / AGENTS.md tell it how to work.

This is the first Windows version: no hardware ray tracing yet (lighting uses the probe and screen-space paths) and
no packaged-game builds yet (tools/package.sh is macOS only for now). Windows may warn that the download is from an
unknown publisher: More info > Run anyway.

Kairn is licensed under the Apache License 2.0 (LICENSE). Anything you ship that is built with it must keep the
NOTICE file's credit with it.
EOF

echo "== zip"
"$PY" - "$OUT" "$NAME" <<'PYEOF'
import os, sys, zipfile
out, name = sys.argv[1], sys.argv[2]
with zipfile.ZipFile(os.path.join(out, name + ".zip"), "w", zipfile.ZIP_DEFLATED, compresslevel=9) as z:
    for base, dirs, files in os.walk(os.path.join(out, name)):
        for f in files:
            p = os.path.join(base, f)
            z.write(p, os.path.relpath(p, out))
PYEOF
ls -la "$OUT/$NAME.zip"
echo "== done"

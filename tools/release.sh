#!/usr/bin/env bash
# Build the downloadable engine (docs/shipping.md, "Releasing Kairn"):
#   dist/Kairn-<version>-macOS/        bin/kairn, lib/libphonon.dylib, slang/ (shader compiler), data/, shaders/,
#                                      projects/, docs/, tools/, the licences and NOTICE; .kairn-sdk marks the folder
#   dist/Kairn-<version>-macOS.zip     the same, zipped
#   dist/Kairn-Open-World-<version>-macOS.zip   with --demo: the openworld project packaged as a playable app
# Usage: tools/release.sh [--sign "Developer ID Application: Name (TEAMID)"] [--notarize <keychain-profile>] [--demo]
#   --notarize needs credentials saved once with:
#     xcrun notarytool store-credentials <profile> --apple-id <apple id> --team-id <TEAMID>
#   Without --sign everything is signed ad hoc: it runs here, and elsewhere after right-click > Open.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
IDENTITY="-"; PROFILE=""; DEMO=0
while [[ $# -gt 0 ]]; do
  case "$1" in
    --sign) IDENTITY="$2"; shift 2 ;;
    --notarize) PROFILE="$2"; shift 2 ;;
    --demo) DEMO=1; shift ;;
    *) echo "usage: tools/release.sh [--sign identity] [--notarize profile] [--demo]" >&2; exit 2 ;;
  esac
done
[[ -n "$PROFILE" && "$IDENTITY" == "-" ]] && { echo "--notarize needs --sign with a Developer ID identity" >&2; exit 2; }

VERSION="$(sed -nE 's/^project\(Kairn VERSION ([0-9.]+).*/\1/p' "$ROOT/CMakeLists.txt")"
NAME="Kairn-$VERSION-macOS"
OUT="$ROOT/dist"
D="$OUT/$NAME"
TP="$ROOT/third_party"

echo "== build"
"$ROOT/tools/build.sh" > /dev/null

echo "== assemble $D"
rm -rf "$D" "$OUT/$NAME.zip"
mkdir -p "$D/bin" "$D/lib" "$D/slang/bin" "$D/slang/lib" "$D/tools"
cp "$ROOT/build/kairn" "$D/bin/"
for rp in $(otool -l "$D/bin/kairn" | awk '/LC_RPATH/{getline; getline; print $2}'); do
  install_name_tool -delete_rpath "$rp" "$D/bin/kairn" 2> /dev/null || true
done
install_name_tool -add_rpath "@executable_path/../lib" "$D/bin/kairn"
cp "$TP/steamaudio/lib/osx/libphonon.dylib" "$D/lib/"
# The shader compiler and what slangc loads for Metal (not the LLVM backend or gfx).
cp "$TP/slang/bin/slangc" "$D/slang/bin/"
cp -R "$TP"/slang/lib/libslang-compiler.* "$TP"/slang/lib/libslang-glsl-module-* "$TP"/slang/lib/libslang-glslang-* \
  "$TP"/slang/lib/slang-standard-module-* "$D/slang/lib/"
rsync -a --exclude '.DS_Store' "$ROOT/data" "$ROOT/shaders" "$ROOT/docs" "$D/"
# Only the projects in git: anything else in projects/ is someone's own (or private) work and never ships.
mkdir -p "$D/projects"
for p in $(git -C "$ROOT" ls-files projects | cut -d/ -f2 | sort -u); do
  rsync -a --exclude '.DS_Store' --exclude 'saves/' "$ROOT/projects/$p" "$D/projects/"
done
cp "$ROOT"/tools/{run.sh,cook.sh,package.sh,mcp_call.py,notices.sh} "$D/tools/"
cp "$ROOT"/{README.md,LICENSE,NOTICE,THIRD_PARTY_NOTICES.md,CHANGELOG.md,CLAUDE.md,AGENTS.md,.mcp.json} "$D/"
"$ROOT/tools/notices.sh" "$D/THIRD_PARTY_LICENSES.txt" > /dev/null
echo "$VERSION" > "$D/.kairn-sdk"
cat > "$D/START_HERE.md" <<EOF
# Kairn $VERSION for macOS

Kairn is an open-world game engine you build with Claude (or another AI) through MCP. Docs: https://buzzcloud.win/kairn/

Needs a Mac with Apple silicon and macOS 26 or later. Nothing else to install.

This build is not notarized by Apple yet. If macOS refuses to run it ("cannot verify the developer"), clear the
download flag once, in Terminal, in this folder:

    xattr -dr com.apple.quarantine .

    tools/run.sh                       # the sample project; MCP on http://127.0.0.1:7777/mcp
    tools/run.sh projects/openworld    # the open-world test project
    cp -R projects/sandbox projects/mygame && tools/run.sh projects/mygame   # start your own game

Open Claude Code (or Codex) in this folder: .mcp.json connects it to the running engine, and CLAUDE.md / AGENTS.md
tell it how to work. tools/package.sh projects/mygame makes a standalone app of your game.

Kairn is licensed under the Apache License 2.0 (LICENSE). Anything you ship that is built with it must keep the
NOTICE file's credit with it (tools/package.sh puts it in the app for you).
EOF

echo "== sign ($IDENTITY)"
OPTS=()
[[ "$IDENTITY" != "-" ]] && OPTS=(--options runtime --timestamp)
sign() { codesign --force --sign "$IDENTITY" "${OPTS[@]+"${OPTS[@]}"}" "$@"; }
# Libraries first, then the executables that load them.
find "$D/lib" "$D/slang/lib" -type f -name '*.dylib' | while read -r f; do sign "$f"; done
sign "$D/slang/bin/slangc"
sign "$D/bin/kairn"
codesign --verify --strict "$D/bin/kairn" "$D/slang/bin/slangc"

echo "== zip"
# No resource forks or extended attributes: they turn into stray ._ files when unzipped anywhere but Finder.
( cd "$OUT" && ditto -c -k --norsrc --noextattr --keepParent "$NAME" "$NAME.zip" )
if [[ -n "$PROFILE" ]]; then
  echo "== notarize $NAME.zip"
  xcrun notarytool submit "$OUT/$NAME.zip" --keychain-profile "$PROFILE" --wait
fi

if [[ "$DEMO" == 1 ]]; then
  echo "== demo app"
  "$ROOT/tools/package.sh" "$ROOT/projects/openworld" --sign "$IDENTITY" --out "$OUT" > /dev/null
  DEMO_ZIP="$OUT/Kairn-Open-World-$VERSION-macOS.zip"
  rm -f "$DEMO_ZIP"
  ( cd "$OUT" && ditto -c -k --keepParent "Open World.app" "$DEMO_ZIP" )
  if [[ -n "$PROFILE" ]]; then
    xcrun notarytool submit "$DEMO_ZIP" --keychain-profile "$PROFILE" --wait
    xcrun stapler staple "$OUT/Open World.app"
    rm -f "$DEMO_ZIP"; ( cd "$OUT" && ditto -c -k --keepParent "Open World.app" "$DEMO_ZIP" )
  fi
fi

echo "== done"
ls -lh "$OUT"/*.zip | awk '{print $5, $9}'

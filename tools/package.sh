#!/usr/bin/env bash
# Package a project as a standalone, signed macOS app (docs/shipping.md):
#   dist/<Title>.app/Contents/MacOS/<name>            the engine (shipping mode: no MCP, editor or file watching)
#                    /Frameworks/libphonon.dylib       Steam Audio
#                    /Resources/game.json              marks a packaged game
#                    /Resources/licenses/              NOTICE (credit to Kairn), LICENSE, third-party licences
#                    /Resources/game/                  the project, without the model sources (they are cooked)
#                    /Resources/engine/data/           fonts, base styles, the launcher and cinematic overlay
#                    /Resources/cooked/<name>/         cooked models, textures and terrain
#                    /Resources/cooked/shaders/        compiled shaders
# Usage: tools/package.sh <project_dir> [--sign "<identity>"] [--out <dir>]
#   Without --sign the app is signed ad hoc ("-"): it runs on this Mac and on others after right-click > Open.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
# A downloaded engine (tools/release.sh) has bin/kairn and no build step; the repo builds to build/kairn.
if [ -f "$ROOT/.kairn-sdk" ]; then KAIRN="$ROOT/bin/kairn"; else KAIRN="$ROOT/build/kairn"; fi
if [ -f "$ROOT/.kairn-sdk" ]; then PHONON="$ROOT/lib/libphonon.dylib"; else PHONON="$ROOT/third_party/steamaudio/lib/osx/libphonon.dylib"; fi
PROJECT=""; IDENTITY="-"; OUT="$ROOT/dist"
while [[ $# -gt 0 ]]; do
  case "$1" in
    --sign) IDENTITY="$2"; shift 2 ;;
    --out) OUT="$2"; shift 2 ;;
    *) PROJECT="$(cd "$1" && pwd)"; shift ;;
  esac
done
[[ -n "$PROJECT" ]] || { echo "usage: tools/package.sh <project_dir> [--sign identity] [--out dir]" >&2; exit 2; }

NAME="$(python3 -c 'import json,sys,os; p=sys.argv[1]; j=json.load(open(os.path.join(p,"project.json"))) if os.path.exists(os.path.join(p,"project.json")) else {}; print(j.get("name", os.path.basename(p)))' "$PROJECT")"
TITLE="$(python3 -c 'import json,sys,os; p=sys.argv[1]; f=os.path.join(p,"project.json"); j=json.load(open(f)) if os.path.exists(f) else {}; print(j.get("title", j.get("name", os.path.basename(p))))' "$PROJECT")"
VERSION="$(python3 -c 'import json,sys,os; f=os.path.join(sys.argv[1],"project.json"); j=json.load(open(f)) if os.path.exists(f) else {}; print(j.get("version","1.0"))' "$PROJECT")"
BUNDLE_ID="com.kairn.$(echo "$NAME" | tr -cd '[:alnum:]-' | tr '[:upper:]' '[:lower:]')"

if [ ! -f "$ROOT/.kairn-sdk" ]; then echo "== build"; "$ROOT/tools/build.sh" > /dev/null; fi
echo "== cook $NAME"
"$KAIRN" --project "$PROJECT" --cook | grep "cook\]" || { echo "cooking failed" >&2; exit 1; }

APP="$OUT/$TITLE.app"
C="$APP/Contents"
echo "== assemble $APP"
rm -rf "$APP"
mkdir -p "$C/MacOS" "$C/Frameworks" "$C/Resources/game" "$C/Resources/engine" "$C/Resources/cooked/shaders"
cp "$KAIRN" "$C/MacOS/$NAME"
cp "$PHONON" "$C/Frameworks/"
# The engine finds Steam Audio next to itself, never in the source tree.
for rp in $(otool -l "$C/MacOS/$NAME" | awk '/LC_RPATH/{getline; getline; print $2}'); do
  install_name_tool -delete_rpath "$rp" "$C/MacOS/$NAME" 2> /dev/null || true
done
install_name_tool -add_rpath "@executable_path/../Frameworks" "$C/MacOS/$NAME"
# The project without model sources (cooked) and without development leftovers.
rsync -a --exclude '*.glb' --exclude '*.gltf' --exclude '*.bin' --exclude '*.fbx' --exclude '*.obj' \
  --exclude '.DS_Store' --exclude 'saves/' "$PROJECT/" "$C/Resources/game/"
rsync -a --exclude '.DS_Store' "$ROOT/data" "$C/Resources/engine/"
# Kairn is Apache-2.0: a game built on it carries its NOTICE (the credit) and the bundled libraries' licences.
mkdir -p "$C/Resources/licenses"
cp "$ROOT/NOTICE" "$ROOT/LICENSE" "$C/Resources/licenses/"
if [ -f "$ROOT/THIRD_PARTY_LICENSES.txt" ]; then cp "$ROOT/THIRD_PARTY_LICENSES.txt" "$C/Resources/licenses/"
else "$ROOT/tools/notices.sh" "$C/Resources/licenses/THIRD_PARTY_LICENSES.txt" > /dev/null; fi
rsync -a "$ROOT/build/cooked/$NAME/" "$C/Resources/cooked/$NAME/"
# Shaders: the latest build of each (<stem>.metal), not the hashed history.
for f in "$ROOT"/build/cooked/shaders/*.metal; do
  base="$(basename "$f")"
  [[ "$base" =~ ^[^.]+\.metal$ ]] && cp "$f" "$C/Resources/cooked/shaders/"
done
printf '{"project": "%s", "version": "%s"}\n' "$NAME" "$VERSION" > "$C/Resources/game.json"
# The oldest macOS the engine binary runs on (its LC_BUILD_VERSION), so Finder refuses older systems with a clear message.
MINOS=$(otool -l "$KAIRN" | awk '/LC_BUILD_VERSION/{f=1} f && $1=="minos"{print $2; exit}')
cat > "$C/Info.plist" <<PLIST
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>CFBundleName</key><string>$TITLE</string>
  <key>CFBundleDisplayName</key><string>$TITLE</string>
  <key>CFBundleIdentifier</key><string>$BUNDLE_ID</string>
  <key>CFBundleExecutable</key><string>$NAME</string>
  <key>CFBundlePackageType</key><string>APPL</string>
  <key>CFBundleShortVersionString</key><string>$VERSION</string>
  <key>CFBundleVersion</key><string>$VERSION</string>
  <key>LSMinimumSystemVersion</key><string>${MINOS:-26.0}</string>
  <key>LSApplicationCategoryType</key><string>public.app-category.games</string>
  <key>NSHighResolutionCapable</key><true/>
  <key>NSSupportsAutomaticGraphicsSwitching</key><true/>
</dict>
</plist>
PLIST

echo "== sign ($IDENTITY)"
OPTS=()
[[ "$IDENTITY" != "-" ]] && OPTS=(--options runtime --timestamp)
codesign --force --sign "$IDENTITY" "${OPTS[@]+"${OPTS[@]}"}" "$C/Frameworks/libphonon.dylib"
codesign --force --sign "$IDENTITY" "${OPTS[@]+"${OPTS[@]}"}" "$APP"
codesign --verify --deep --strict "$APP"
echo "== done: $APP ($(du -sh "$APP" | cut -f1))"

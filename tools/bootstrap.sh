#!/usr/bin/env bash
# Kairn bootstrap: installs build tools and pinned third-party dependencies.
# Safe to re-run; skips anything already present.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
TP="$ROOT/third_party"
mkdir -p "$TP"

# --- Build tools (CMake + Ninja from PyPI, no Homebrew needed) ---
if [ ! -x "$ROOT/.tools/venv/bin/cmake" ]; then
  python3 -m venv "$ROOT/.tools/venv"
  "$ROOT/.tools/venv/bin/pip" install -q --upgrade pip
  "$ROOT/.tools/venv/bin/pip" install -q cmake ninja
fi

# --- Source dependencies: name | repo | tag ---
DEPS=(
  "SDL|https://github.com/libsdl-org/SDL.git|release-3.4.22"
  "flecs|https://github.com/SanderMertens/flecs.git|v4.2.0"
  "luau|https://github.com/luau-lang/luau.git|0.749"
  "cpp-httplib|https://github.com/yhirose/cpp-httplib.git|v0.70.0"
  "json|https://github.com/nlohmann/json.git|v3.12.0"
  "stb|https://github.com/nothings/stb.git|master"
  "fastgltf|https://github.com/spnda/fastgltf.git|v1.0.2"
  "meshoptimizer|https://github.com/zeux/meshoptimizer.git|v1.3"
  "ufbx|https://github.com/ufbx/ufbx.git|v0.24.0"
  "JoltPhysics|https://github.com/jrouwe/JoltPhysics.git|v5.7.0"
  "imgui|https://github.com/ocornut/imgui.git|v1.93.1"
  "recastnavigation|https://github.com/recastnavigation/recastnavigation.git|v1.6.0"
  "miniaudio|https://github.com/mackron/miniaudio.git|0.11.26"
  "freetype|https://github.com/freetype/freetype.git|VER-2-15-0"
  "RmlUi|https://github.com/mikke89/RmlUi.git|6.3"
)
for d in "${DEPS[@]}"; do
  IFS='|' read -r name url tag <<< "$d"
  if [ ! -d "$TP/$name" ]; then
    echo "==> $name @ $tag"
    git clone -q --depth 1 --branch "$tag" "$url" "$TP/$name"
  fi
done

# --- Slang shader compiler (prebuilt) ---
SLANG_VER="2026.23.1"
if [ ! -x "$TP/slang/bin/slangc" ]; then
  echo "==> slang $SLANG_VER"
  ARCH="$(uname -m)"; [ "$ARCH" = "arm64" ] && ARCH="aarch64"
  mkdir -p "$TP/slang"
  curl -sSL "https://github.com/shader-slang/slang/releases/download/v$SLANG_VER/slang-$SLANG_VER-macos-$ARCH.tar.gz" \
    | tar -xz -C "$TP/slang"
fi

# --- Steam Audio (prebuilt; Apache 2.0, github.com/ValveSoftware/steam-audio): headers + this platform's library ---
STEAMAUDIO_VER="4.8.1"
if [ ! -f "$TP/steamaudio/lib/osx/libphonon.dylib" ]; then
  echo "==> steamaudio $STEAMAUDIO_VER (181 MB download; only the headers and the macOS library are kept)"
  TMP="$(mktemp -d)"
  curl -sSL -o "$TMP/sa.zip" "https://github.com/ValveSoftware/steam-audio/releases/download/v$STEAMAUDIO_VER/steamaudio_$STEAMAUDIO_VER.zip"
  unzip -q "$TMP/sa.zip" 'steamaudio/include/*' 'steamaudio/lib/osx/libphonon.dylib' -d "$TMP"
  mkdir -p "$TP/steamaudio/lib/osx"
  cp -R "$TMP/steamaudio/include" "$TP/steamaudio/"
  cp "$TMP/steamaudio/lib/osx/libphonon.dylib" "$TP/steamaudio/lib/osx/"
  rm -rf "$TMP"
fi

# --- ENet (MIT, enet.bespin.org): reliable/unreliable UDP for engine/net. Only the C sources and headers are kept
# (the archive also holds prebuilt Windows .lib files).
ENET_VER="1.3.18"
ENET_SHA="2a8a0c5360d68bb4fcd11f2e4c47c69976e8d2c85b109dd7d60b1181a4f85d36"
if [ ! -f "$TP/enet/include/enet/enet.h" ]; then
  echo "==> enet $ENET_VER"
  TMP="$(mktemp -d)"
  curl -sSL -o "$TMP/enet.tar.gz" "http://enet.bespin.org/download/enet-$ENET_VER.tar.gz"
  echo "$ENET_SHA  $TMP/enet.tar.gz" | shasum -a 256 -c - >/dev/null || { echo "enet download checksum mismatch"; exit 1; }
  tar -xzf "$TMP/enet.tar.gz" -C "$TMP"
  mkdir -p "$TP/enet/include"
  cp "$TMP/enet-$ENET_VER"/*.c "$TMP/enet-$ENET_VER"/{LICENSE,README,ChangeLog} "$TP/enet/"
  cp -R "$TMP/enet-$ENET_VER/include/enet" "$TP/enet/include/"
  rm -rf "$TMP"
fi

echo "Bootstrap complete. Build with: tools/build.sh"

#!/usr/bin/env bash
# Kairn bootstrap: installs build tools and pinned third-party dependencies.
# Safe to re-run; skips anything already present.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
TP="$ROOT/third_party"
mkdir -p "$TP"

# macOS, or Windows under Git Bash (MINGW/MSYS): Windows gets its own Slang and Steam Audio builds.
case "$(uname -s)" in MINGW*|MSYS*|CYGWIN*) WINDOWS=1 ;; *) WINDOWS=0 ;; esac
# unzip_to <zip> <dir> [prefix...]: extract (only the members under the prefixes). Python, since Git Bash has no unzip.
unzip_to() { "$PY" -c 'import sys, zipfile
z = zipfile.ZipFile(sys.argv[1]); pre = tuple(sys.argv[3:])
z.extractall(sys.argv[2], [n for n in z.namelist() if not pre or n.startswith(pre)])' "$@"; }
sha256() { if command -v sha256sum > /dev/null; then sha256sum "$1"; else shasum -a 256 "$1"; fi | cut -d' ' -f1; }

# --- Build tools (CMake + Ninja from PyPI, no Homebrew needed) ---
if [ "$WINDOWS" = 1 ]; then VBIN="$ROOT/.tools/venv/Scripts"; PY=python; else VBIN="$ROOT/.tools/venv/bin"; PY=python3; fi
if [ ! -x "$VBIN/cmake" ] && [ ! -x "$VBIN/cmake.exe" ]; then
  $PY -m venv "$ROOT/.tools/venv"
  "$VBIN/python" -m pip install -q --upgrade pip
  "$VBIN/python" -m pip install -q cmake ninja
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
if [ "$WINDOWS" = 1 ] && [ ! -f "$TP/slang/bin/slangc.exe" ]; then
  echo "==> slang $SLANG_VER (windows-x86_64)"
  TMP="$(mktemp -d)"
  curl -fsSL -o "$TMP/slang.zip" "https://github.com/shader-slang/slang/releases/download/v$SLANG_VER/slang-$SLANG_VER-windows-x86_64.zip"
  mkdir -p "$TP/slang"
  unzip_to "$TMP/slang.zip" "$TP/slang"
  rm -rf "$TMP"
elif [ "$WINDOWS" = 0 ] && [ ! -x "$TP/slang/bin/slangc" ]; then
  echo "==> slang $SLANG_VER"
  ARCH="$(uname -m)"; [ "$ARCH" = "arm64" ] && ARCH="aarch64"
  mkdir -p "$TP/slang"
  curl -sSL "https://github.com/shader-slang/slang/releases/download/v$SLANG_VER/slang-$SLANG_VER-macos-$ARCH.tar.gz" \
    | tar -xz -C "$TP/slang"
fi

# --- Steam Audio (prebuilt; Apache 2.0, github.com/ValveSoftware/steam-audio): headers + this platform's library ---
STEAMAUDIO_VER="4.8.1"
if [ "$WINDOWS" = 1 ]; then SA_LIB="lib/windows-x64"; SA_FILES=(phonon.dll phonon.lib); else SA_LIB="lib/osx"; SA_FILES=(libphonon.dylib); fi
if [ ! -f "$TP/steamaudio/$SA_LIB/${SA_FILES[0]}" ]; then
  echo "==> steamaudio $STEAMAUDIO_VER (181 MB download; only the headers and this platform's library are kept)"
  TMP="$(mktemp -d)"
  curl -fsSL -o "$TMP/sa.zip" "https://github.com/ValveSoftware/steam-audio/releases/download/v$STEAMAUDIO_VER/steamaudio_$STEAMAUDIO_VER.zip"
  unzip_to "$TMP/sa.zip" "$TMP" steamaudio/include/ "steamaudio/$SA_LIB/"
  mkdir -p "$TP/steamaudio/$SA_LIB"
  cp -R "$TMP/steamaudio/include" "$TP/steamaudio/"
  for f in "${SA_FILES[@]}"; do cp "$TMP/steamaudio/$SA_LIB/$f" "$TP/steamaudio/$SA_LIB/"; done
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
  [ "$(sha256 "$TMP/enet.tar.gz")" = "$ENET_SHA" ] || { echo "enet download checksum mismatch"; exit 1; }
  tar -xzf "$TMP/enet.tar.gz" -C "$TMP"
  mkdir -p "$TP/enet/include"
  cp "$TMP/enet-$ENET_VER"/*.c "$TMP/enet-$ENET_VER"/{LICENSE,README,ChangeLog} "$TP/enet/"
  cp -R "$TMP/enet-$ENET_VER/include/enet" "$TP/enet/include/"
  rm -rf "$TMP"
fi

# --- DXC, the DirectX shader compiler (Windows only): the Direct3D 12 backend compiles HLSL to DXIL with
# dxcompiler.dll (LLVM licence) and signs it with dxil.dll (Microsoft licence that allows redistribution). Both ship
# next to kairn.exe; the headers are kept for the build.
DXC_TAG="v1.10.2611"
DXC_ZIP="dxc_2026_11_26.zip"
DXC_SHA="c3a3a2ae487b80907671eb2b141749a875fe316f50de228d1bf20eb96374f113"
if [ "$WINDOWS" = 1 ] && [ ! -f "$TP/dxc/bin/dxcompiler.dll" ]; then
  echo "==> dxc $DXC_TAG (32 MB download; only the two DLLs, headers and licences are kept)"
  TMP="$(mktemp -d)"
  curl -fsSL -o "$TMP/dxc.zip" "https://github.com/microsoft/DirectXShaderCompiler/releases/download/$DXC_TAG/$DXC_ZIP"
  [ "$(sha256 "$TMP/dxc.zip")" = "$DXC_SHA" ] || { echo "dxc download checksum mismatch"; exit 1; }
  unzip_to "$TMP/dxc.zip" "$TMP/x"
  mkdir -p "$TP/dxc/bin" "$TP/dxc/inc"
  cp "$TMP/x/bin/x64/dxcompiler.dll" "$TMP/x/bin/x64/dxil.dll" "$TP/dxc/bin/" \
    || { echo "dxc: unexpected archive layout:"; find "$TMP/x" -maxdepth 3 | head -40; exit 1; }
  cp "$TMP"/x/inc/*.h "$TP/dxc/inc/"
  find "$TMP/x" -maxdepth 1 -iname 'license*' -exec cp {} "$TP/dxc/" \;
  rm -rf "$TMP"
fi

echo "Bootstrap complete. Build with: tools/build.sh"

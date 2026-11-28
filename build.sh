#!/usr/bin/env bash
# Build an unofficial Linux package of B2B Studio from the official
# Windows installer. This script downloads everything it needs; the
# resulting package is for your own use (see README / legal note).
set -euo pipefail
cd "$(dirname "$0")"

WORK=work
OUT=dist/B2B-Studio-linux
FALLBACK_ELECTRON_VERSION=45.3.2   # matches B2B Studio 2.7.2
INSTALLER_URL=https://b2bstudio.live/download/win

for cmd in curl unzip 7z python3; do
  command -v "$cmd" >/dev/null || { echo "missing prerequisite: $cmd" >&2; exit 1; }
done

mkdir -p "$WORK"

# --- arguments ---------------------------------------------------------------
# Usage: ./build.sh [--pro-audio] [path/to/installer.exe]
#   --pro-audio     install the Pro Audio engine ENABLED. By default the
#                   engine is installed DISABLED (WebAudio is the default
#                   audio path); see launcher/pro-audio.sh. Setting the
#                   environment variable B2B_PRO_AUDIO=1 is equivalent.
PRO_AUDIO=${B2B_PRO_AUDIO:-0}
INSTALLER=
for arg in "$@"; do
  case "$arg" in
    --pro-audio) PRO_AUDIO=1 ;;
    -*) echo "unknown option: $arg (usage: ./build.sh [--pro-audio] [installer.exe])" >&2; exit 2 ;;
    *) [ -z "$INSTALLER" ] && INSTALLER=$arg ;;
  esac
done

# --- 1. official installer -------------------------------------------------
if [ -z "$INSTALLER" ]; then
  INSTALLER="$WORK/B2B-Studio-setup.exe"
  if [ ! -f "$INSTALLER" ]; then
    echo ">> downloading the official Windows installer"
    curl -fL "$INSTALLER_URL" -o "$INSTALLER"
  fi
fi

# --- 2. unpack installer -> Windows app files -------------------------------
if [ ! -f "$WORK/winapp/resources/app.asar" ]; then
  echo ">> extracting installer"
  rm -rf "$WORK/installer" "$WORK/winapp"
  7z x -y "$INSTALLER" -o"$WORK/installer" >/dev/null
  APP7Z=$(find "$WORK/installer" -name 'app-*.7z' | head -1)
  [ -n "$APP7Z" ] || { echo "app-*.7z not found inside the installer" >&2; exit 1; }
  7z x -y "$APP7Z" -o"$WORK/winapp" >/dev/null
fi
WINAPP="$WORK/winapp"
[ -f "$WINAPP/resources/app.asar" ] || { echo "resources/app.asar not found in the extracted app" >&2; exit 1; }

# --- 3. extract app.asar and apply the patches ------------------------------
echo ">> extracting app.asar and applying patches"
rm -rf "$WORK/app-patched"
python3 tools/asar_extract.py "$WINAPP/resources/app.asar" "$WORK/app-patched"

cat patches/main-patch.js    >> "$WORK/app-patched/src/main.js"
cat patches/preload-patch.js >> "$WORK/app-patched/src/preload.cjs"
cp patches/pickpatch.js "$WORK/app-patched/src/pickpatch.js"

# push-to-talk hook: swap in the Linux prebuild of uiohook-napi that ships
# inside the official package (the default build/Release binary is Windows).
UIOHOOK="$WORK/app-patched/node_modules/uiohook-napi"
mkdir -p "$UIOHOOK/build/Release"
cp "$UIOHOOK/prebuilds/linux-x64/uiohook-napi.node" "$UIOHOOK/build/Release/uiohook_napi.node"

# --- 4. Linux Electron runtime ----------------------------------------------
ELECTRON_VERSION=$FALLBACK_ELECTRON_VERSION
if [ -f "$WINAPP/version" ]; then
  V=$(tr -d 'v \r\n' < "$WINAPP/version")
  [ -n "$V" ] && ELECTRON_VERSION=$V
fi
EZIP="$WORK/electron-v$ELECTRON_VERSION-linux-x64.zip"
if [ ! -f "$EZIP" ]; then
  echo ">> downloading Electron v$ELECTRON_VERSION (Linux x64)"
  curl -fL "https://github.com/electron/electron/releases/download/v$ELECTRON_VERSION/electron-v$ELECTRON_VERSION-linux-x64.zip" -o "$EZIP"
fi
rm -rf "$WORK/electron"
mkdir -p "$WORK/electron"
unzip -q "$EZIP" -d "$WORK/electron"

# --- 5. assemble -------------------------------------------------------------
echo ">> assembling $OUT"
rm -rf dist
mkdir -p "$OUT/app"
cp -r "$WORK/electron/." "$OUT/app/"
mv "$OUT/app/electron" "$OUT/app/B2B Studio"
rm -f "$OUT/app/resources/default_app.asar"
# official resources (helpers, app.asar.unpacked), minus app.asar itself:
cp -r "$WINAPP/resources/." "$OUT/app/resources/"
rm -f "$OUT/app/resources/app.asar"
cp -r "$WORK/app-patched" "$OUT/app/resources/app"

cp launcher/b2b-studio launcher/install.sh launcher/pro-audio.sh "$OUT/"
chmod +x "$OUT/b2b-studio" "$OUT/install.sh" "$OUT/pro-audio.sh" "$OUT/app/B2B Studio"
cp README.md "$OUT/"

# --- 6. compatible audio engine (optional, OFF by default) --------------------
# Build the protocol-compatible engine in engine/ and install it into the
# package's <resources>/engine/. The engine is optional and OFF BY DEFAULT:
# unless --pro-audio is given, the binary is installed as
# "b2b-engine.disabled", which the shell does not pick up, so the package
# runs on the standard WebAudio path. An install can be switched at any
# time with ./pro-audio.sh on|off inside the package (restart the app
# afterwards). This step needs g++ and make; the PipeWire/ALSA dev
# packages are optional — the engine compiles with whichever backends
# their headers enable (null at minimum), and the notes below say which
# ones were compiled in. Without a compiler the engine is left out
# entirely and the package is WebAudio-only.
if [ "$PRO_AUDIO" = 1 ]; then
  ENGINE_BIN="$OUT/app/resources/engine/b2b-engine"
else
  ENGINE_BIN="$OUT/app/resources/engine/b2b-engine.disabled"
fi
if command -v g++ >/dev/null && command -v make >/dev/null; then
  echo ">> building the compatible audio engine (engine/)"
  BACKENDS="null"
  if command -v pkg-config >/dev/null && pkg-config --exists libpipewire-0.3 2>/dev/null; then
    BACKENDS="pipewire, $BACKENDS"
  else
    echo "   note: libpipewire-0.3-dev not found — PipeWire backend not compiled in (install it to enable)"
  fi
  if { command -v pkg-config >/dev/null && pkg-config --exists alsa 2>/dev/null; } || [ -f /usr/include/alsa/asoundlib.h ]; then
    BACKENDS="alsa, $BACKENDS"
  else
    echo "   note: libasound2-dev not found — ALSA backend and mic capture not compiled in (install it to enable)"
  fi
  if command -v pkg-config >/dev/null && pkg-config --exists webrtc-audio-processing 2>/dev/null; then
    echo "   mic echo cancellation: WebRTC APM"
  else
    echo "   note: libwebrtc-audio-processing-dev not found — mic AEC uses the built-in NLMS canceller"
  fi
  make -C engine clean >/dev/null
  make -C engine
  mkdir -p "$(dirname "$ENGINE_BIN")"
  cp engine/b2b-engine "$ENGINE_BIN"
  chmod +x "$ENGINE_BIN"
  if [ "$PRO_AUDIO" = 1 ]; then
    echo ">> engine installed ENABLED at $ENGINE_BIN (backends: $BACKENDS)"
    echo "   Pro Audio is ON for this package; disable it with ./pro-audio.sh off inside the package."
  else
    echo ">> engine installed DISABLED at $ENGINE_BIN (backends: $BACKENDS)"
    echo "   Pro Audio engine skipped by default — WebAudio is the default audio path."
    echo "   Enable it with ./pro-audio.sh on inside the package (then restart the app),"
    echo "   or pass --pro-audio to build.sh to install it enabled."
  fi
else
  echo ">> NOTE: g++ or make not found — skipping the audio engine build." >&2
  echo "   The package will run on the WebAudio path only (no Pro Audio engine included)." >&2
  echo "   Install g++ and make, then re-run build.sh, to include the (optional) engine." >&2
fi

(cd dist && tar -czf ../B2B-Studio-linux.tar.gz B2B-Studio-linux)
echo ">> done: dist/B2B-Studio-linux/ and B2B-Studio-linux.tar.gz"
echo "   run:  cd dist/B2B-Studio-linux && ./install.sh && ./b2b-studio"

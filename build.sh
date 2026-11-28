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

# --- 1. official installer -------------------------------------------------
INSTALLER=${1:-}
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

cp launcher/b2b-studio launcher/install.sh "$OUT/"
chmod +x "$OUT/b2b-studio" "$OUT/install.sh" "$OUT/app/B2B Studio"
cp README.md "$OUT/"

(cd dist && tar -czf ../B2B-Studio-linux.tar.gz B2B-Studio-linux)
echo ">> done: dist/B2B-Studio-linux/ and B2B-Studio-linux.tar.gz"
echo "   run:  cd dist/B2B-Studio-linux && ./install.sh && ./b2b-studio"

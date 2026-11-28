#!/bin/bash
# B2B Studio (unofficial Linux) installer:
# registers the b2bstudio:// URL scheme so the Google sign-in
# return button ("OPEN B2B STUDIO") in the browser reaches the app.
set -e
APPDIR="$(cd "$(dirname "$0")" && pwd)"
DESKTOP_DIR="$HOME/.local/share/applications"
mkdir -p "$DESKTOP_DIR"
cat > "$DESKTOP_DIR/b2bstudio.desktop" <<EOF
[Desktop Entry]
Type=Application
Name=B2B Studio
Comment=Unofficial Linux build
Exec="$APPDIR/b2b-studio" %u
Terminal=false
Categories=Audio;Music;
MimeType=x-scheme-handler/b2bstudio;
StartupWMClass=B2B Studio
EOF
chmod +x "$APPDIR/b2b-studio" "$APPDIR/app/B2B Studio" 2>/dev/null || true
xdg-mime default b2bstudio.desktop x-scheme-handler/b2bstudio
command -v update-desktop-database >/dev/null && update-desktop-database "$DESKTOP_DIR" || true
echo "Registered: $(xdg-mime query default x-scheme-handler/b2bstudio)"
echo 'Test with: xdg-open "b2bstudio://google"  (the app should launch / come to front)'

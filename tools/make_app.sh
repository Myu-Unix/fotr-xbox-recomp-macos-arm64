#!/bin/sh
# Makes a small macOS app that launches the port, for the Dock or Launchpad: make app
#
#   tools/make_app.sh [destination.app]     (default ~/Applications/FOTR.app)
#
# Icon: if fotr-icon.png is in the repository root (or FOTR_ICON names a PNG), it becomes the app's icon. That
# file is git-ignored: bring your own (README, App icon).
#
# The app holds no game code or data: only a launcher script that changes to this repository's folder (where
# fotr.ini and build/hdd are) and runs build/bin/fotr, its output going to build/fotr.log. Make it again if
# the repository moves.
set -e
REPO=$(cd "$(dirname "$0")/.." && pwd)
APP=${1:-$HOME/Applications/FOTR.app}
ICON=${FOTR_ICON:-$REPO/fotr-icon.png}

rm -rf "$APP"
mkdir -p "$APP/Contents/MacOS" "$APP/Contents/Resources"

# Optional icon: PNG -> iconset (sizes up to the source's) -> icns
ICONKEY=
if [ -f "$ICON" ]; then
    TMP=$(mktemp -d)
    SET="$TMP/fotr.iconset"
    mkdir "$SET"
    SRC=$(sips -g pixelWidth "$ICON" | awk '/pixelWidth/ {print $2}')
    for n in 16 32 128 256 512; do
        if [ "$n" -le "$SRC" ]; then sips -z $n $n "$ICON" --out "$SET/icon_${n}x${n}.png" >/dev/null; fi
        if [ $((n * 2)) -le "$SRC" ]; then sips -z $((n * 2)) $((n * 2)) "$ICON" --out "$SET/icon_${n}x${n}@2x.png" >/dev/null; fi
    done
    iconutil -c icns "$SET" -o "$APP/Contents/Resources/fotr.icns"
    rm -rf "$TMP"
    ICONKEY='<key>CFBundleIconFile</key><string>fotr</string>'
    echo "icon: $ICON"
fi

cat > "$APP/Contents/Info.plist" <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>CFBundleName</key><string>FOTR</string>
  <key>CFBundleDisplayName</key><string>FOTR</string>
  <key>CFBundleIdentifier</key><string>local.fotr-port.launcher</string>
  <key>CFBundleExecutable</key><string>fotr-launcher</string>
  <key>CFBundlePackageType</key><string>APPL</string>
  <key>CFBundleVersion</key><string>1</string>
  <key>CFBundleShortVersionString</key><string>1.0</string>
  <key>LSMinimumSystemVersion</key><string>13.0</string>
  <key>NSHighResolutionCapable</key><true/>
  <key>LSApplicationCategoryType</key><string>public.app-category.games</string>
  $ICONKEY
</dict>
</plist>
EOF

cat > "$APP/Contents/MacOS/fotr-launcher" <<EOF
#!/bin/sh
cd "$REPO" || exit 1
if [ ! -x build/bin/fotr ]; then
    osascript -e 'display alert "FOTR" message "build/bin/fotr is missing: run make port in $REPO."'
    exit 1
fi
exec build/bin/fotr "\$@" > build/fotr.log 2>&1
EOF
chmod +x "$APP/Contents/MacOS/fotr-launcher"

# Register the bundle so Finder and the Dock pick it up at once
/System/Library/Frameworks/CoreServices.framework/Frameworks/LaunchServices.framework/Support/lsregister -f "$APP" 2>/dev/null || true
echo "made $APP: drag it to the Dock"

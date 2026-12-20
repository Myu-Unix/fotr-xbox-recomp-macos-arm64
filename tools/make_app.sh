#!/bin/sh
# Makes a small macOS app that launches the port, for the Dock or Launchpad: make app
#
#   tools/make_app.sh [destination.app]     (default ~/Applications/FOTR.app)
#
# The app holds no game code or data: only a launcher script that changes to this repository's folder (where
# fotr.ini and build/hdd are) and runs build/bin/fotr, its output going to build/fotr.log. Make it again if
# the repository moves.
set -e
REPO=$(cd "$(dirname "$0")/.." && pwd)
APP=${1:-$HOME/Applications/FOTR.app}

rm -rf "$APP"
mkdir -p "$APP/Contents/MacOS"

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

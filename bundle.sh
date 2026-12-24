#!/bin/sh
# Builds dist/Bloodstream.app. macOS only grants audio input to apps that say why they need it.
set -eu
cd "$(dirname "$0")"
# Built aside and swapped in, so a copy that is open keeps running.
NEW=dist/new/Bloodstream.app
APP=$NEW/Contents
mkdir -p "$APP/MacOS" "$APP/Resources"
cp native/Bloodstream.icns "$APP/Resources/"
blood build bloodstream.main --release -o "$APP/MacOS/Bloodstream"
cat > "$APP/Info.plist" <<'P'
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
<key>CFBundleName</key><string>Bloodstream</string>
<key>CFBundleIdentifier</key><string>local.bloodstream</string>
<key>CFBundleExecutable</key><string>Bloodstream</string>
<key>CFBundleIconFile</key><string>Bloodstream</string>
<key>CFBundlePackageType</key><string>APPL</string>
<key>CFBundleShortVersionString</key><string>0.1.0</string>
<key>NSHighResolutionCapable</key><true/>
<key>NSMicrophoneUsageDescription</key><string>Bloodstream listens to your guitar through your audio interface.</string>
</dict></plist>
P
codesign --force --sign - "$NEW"
rm -rf dist/Bloodstream.app
mv "$NEW" dist/Bloodstream.app
echo "Built dist/Bloodstream.app"

#!/bin/sh
# Makes build/dist/BloodVNC.app and a zip from build/bin/bloodvnc.
#   VERSION=0.1.0 native/macos/package.sh
# Signed ad hoc unless SIGN_ID names a certificate. Ad hoc builds lose their privacy approvals on every update.
set -eu
cd "$(dirname "$0")/../.."
bin=${BIN:-build/bin/bloodvnc}
version=${VERSION:-0.0.1}
id=io.github.strnadchristopher.bloodvnc
dist=build/dist
app=$dist/BloodVNC.app
src=native/macos/app
rm -rf "$app"
mkdir -p "$app/Contents/MacOS" "$app/Contents/Resources" "$app/Contents/Library/LaunchAgents"
cp "$bin" "$app/Contents/MacOS/bloodvnc"
strip -x "$app/Contents/MacOS/bloodvnc"
sed -e "s/@VERSION@/$version/" -e "s/@BUILD@/${BUILD:-1}/" "$src/Info.plist" > "$app/Contents/Info.plist"
cp "$src/$id.host.plist" "$app/Contents/Library/LaunchAgents/"
cp "$src/$id.login.plist" "$src/login-service.sh" "$app/Contents/Resources/"
chmod 755 "$app/Contents/Resources/login-service.sh"
[ ! -f "$src/AppIcon.icns" ] || { cp "$src/AppIcon.icns" "$app/Contents/Resources/"; plutil -insert CFBundleIconFile -string AppIcon "$app/Contents/Info.plist"; }
plutil -lint -s "$app/Contents/Info.plist" "$app/Contents/Library/LaunchAgents/"*.plist "$app/Contents/Resources/"*.plist
if [ -n "${SIGN_ID:-}" ]; then
    codesign --force --options runtime --timestamp --sign "$SIGN_ID" "$app"
else
    codesign --force --sign - --identifier "$id" "$app"
fi
codesign --verify --strict "$app"
zip=$dist/BloodVNC-$version-macos-arm64.zip
rm -f "$zip"
ditto -c -k --keepParent "$app" "$zip"
(cd "$dist" && shasum -a 256 "$(basename "$zip")" | tee "$(basename "$zip").sha256")

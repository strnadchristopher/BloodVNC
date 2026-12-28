#!/bin/sh
# Makes build/dist/BloodVNC.app and a zip from build/bin/bloodvnc and build/bin/bloodvnc-window.
#   VERSION=0.1.0 native/macos/package.sh
# Every build uses the hardened runtime, so what we test is what we ship. How it is signed:
#   (nothing)       ad hoc. Loses its privacy approvals on every update; downloads are blocked by Gatekeeper.
#   KEYCHAIN=file   the throwaway certificate from dev-identity.sh. Approvals should survive rebuilds on that Mac. Add
#                   TEAM_ID=... to let a later Developer ID build of that team keep them too. Never publish these.
#   SIGN_ID="Developer ID Application: ..."   for release. Add NOTARY_PROFILE=name to notarize and staple; make it once
#                   with: xcrun notarytool store-credentials name
set -eu
cd "$(dirname "$0")/../.."
bin=${BIN:-build/bin}
version=${VERSION:-0.0.1}
id=io.github.strnadchristopher.bloodvnc
dist=build/dist
app=$dist/BloodVNC.app
src=native/macos/app
rm -rf "$app"
mkdir -p "$app/Contents/MacOS" "$app/Contents/Resources" "$app/Contents/Library/LaunchAgents"
cp "$bin/bloodvnc" "$bin/bloodvnc-window" "$app/Contents/MacOS/"
strip -x "$app/Contents/MacOS/"*
sed -e "s/@VERSION@/$version/" -e "s/@BUILD@/${BUILD:-1}/" "$src/Info.plist" > "$app/Contents/Info.plist"
cp "$src/$id.host.plist" "$app/Contents/Library/LaunchAgents/"
cp "$src/$id.login.plist" "$src/login-service.sh" "$src/AppIcon.icns" "$src/"Tray*Template*.png LICENSE "$app/Contents/Resources/"
# What is linked into the two programs, with each project's own licence text. A missing one stops the build.
# There is no wgpu-native here: on the Mac, Blood draws with Metal.
blood=${BLOOD_HOME:-$HOME/.local/blood-0.0.25}
section() { printf '\n\n======== %s ========\n\n' "$1"; }
{
    echo "BloodVNC includes the following software and font."
    section "libsodium, https://libsodium.org"
    tar xzOf "${BLOODVNC_CACHE:-$HOME/.cache/bloodvnc-deps}"/libsodium-*.tar.gz '*/LICENSE'
    section "Inter, the font, https://rsms.me/inter"
    cat third_party/Inter-OFL.txt
    section "Blood, https://github.com/anomalyco/blood"
    cat "$blood/LICENSE"
    section "Included in Blood"
    cat "$blood/THIRD-PARTY-NOTICES.md" "$blood/UNICODE-LICENSE.txt"
} > "$app/Contents/Resources/THIRD-PARTY.txt"
chmod 755 "$app/Contents/Resources/login-service.sh"
plutil -lint -s "$app/Contents/Info.plist" "$app/Contents/Library/LaunchAgents/"*.plist "$app/Contents/Resources/"*.plist
# The inner program first, then the bundle, which seals it.
sign() {
    if [ -n "${SIGN_ID:-}" ]; then
        codesign --force --options runtime --timestamp --sign "$SIGN_ID" --identifier "$1" "$2"
    elif [ -n "${KEYCHAIN:-}" ]; then
        leaf=$(security find-certificate -c "BloodVNC lab" -Z "$KEYCHAIN" | sed -n 's/^SHA-1 hash: //p')
        rule="certificate leaf = H\"$leaf\""
        [ -z "${TEAM_ID:-}" ] || rule="($rule or (anchor apple generic and certificate leaf[subject.OU] = \"$TEAM_ID\"))"
        codesign --force --options runtime --timestamp=none --keychain "$KEYCHAIN" --sign "$leaf" --identifier "$1" \
            --requirements "=designated => identifier \"$1\" and $rule" "$2"
    else
        codesign --force --options runtime --sign - --identifier "$1" "$2"
    fi
}
sign "$id.tool" "$app/Contents/MacOS/bloodvnc"
sign "$id" "$app"
codesign --verify --strict "$app"
zip=$dist/BloodVNC-$version-macos-arm64.zip
rm -f "$zip"
ditto -c -k --keepParent "$app" "$zip"
if [ -n "${NOTARY_PROFILE:-}" ]; then
    : "${SIGN_ID:?notarizing needs SIGN_ID}"
    # notarytool can exit 0 for a rejected upload; stapling then fails and stops us here.
    xcrun notarytool submit "$zip" --keychain-profile "$NOTARY_PROFILE" --wait
    xcrun stapler staple "$app"
    spctl --assess --type execute --verbose=2 "$app"
    rm -f "$zip"
    ditto -c -k --keepParent "$app" "$zip"
fi
(cd "$dist" && shasum -a 256 "$(basename "$zip")" | tee "$(basename "$zip").sha256")

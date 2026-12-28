#!/bin/sh
# Makes a throwaway signing certificate in its own keychain file, for test builds on one Mac:
#   native/macos/dev-identity.sh DIR && KEYCHAIN=DIR/lab.keychain-db native/macos/package.sh
# macOS then sees each rebuild as the same app. The key stays in DIR: anything that can read it can use the app's
# privacy approvals, so delete DIR when testing ends. Nothing is trusted system-wide. Over SSH the keychain locks again
# when you log out, so run this first each time.
set -eu
umask 077
mkdir -p "$1"
cd "$1"
k=$PWD/lab.keychain-db
if [ ! -f "$k" ]; then
    openssl rand -hex 24 > password
    printf '[req]\ndistinguished_name=d\nx509_extensions=x\nprompt=no\n[d]\nCN=BloodVNC lab\n[x]\nkeyUsage=critical,digitalSignature\nextendedKeyUsage=critical,codeSigning\nbasicConstraints=critical,CA:false\n' > conf
    openssl req -x509 -newkey rsa:2048 -nodes -days 365 -config conf -keyout key -out cert 2>/dev/null
    openssl pkcs12 -export -inkey key -in cert -out p12 -passout file:password
    security create-keychain -p "$(cat password)" "$k"
    security set-keychain-settings "$k"
    security unlock-keychain -p "$(cat password)" "$k"
    security import p12 -f pkcs12 -k "$k" -P "$(cat password)" -T /usr/bin/codesign >/dev/null
    security set-key-partition-list -S apple-tool:,apple: -s -k "$(cat password)" "$k" >/dev/null
    rm -f key cert conf p12
fi
security unlock-keychain -p "$(cat password)" "$k"

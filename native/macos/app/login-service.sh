#!/bin/sh
# Installs or removes the host that runs at the macOS login window. Run as root:
#   login-service.sh install|remove UID
# UID is the person whose paired devices may connect there.
set -eu
PATH=/usr/bin:/bin:/usr/sbin:/sbin
id=io.github.strnadchristopher.bloodvnc.login
agent=/Library/LaunchAgents/$id.plist
copy=/Library/PrivilegedHelperTools/BloodVNC.app
[ "$(id -u)" = 0 ] || { echo "run as root" >&2; exit 1; }
case "${1:-}" in
install)
    case "${2:-}" in ''|0|*[!0-9]*) echo "need a user id" >&2; exit 2 ;; esac
    user=$(id -nu "$2")
    home=$(dscl . -read "/Users/$user" NFSHomeDirectory | sed 's/^NFSHomeDirectory: //')
    data="$home/Library/Application Support/BloodVNC"
    [ -d "$data" ] || { echo "open BloodVNC and pair a device first" >&2; exit 3; }
    app=$(cd "$(dirname "$0")/../.." && pwd -P)
    codesign --verify --strict "$app"
    # This runs as root, so it must live where only root can change it.
    mkdir -p /Library/PrivilegedHelperTools
    rm -rf "$copy.new"
    ditto "$app" "$copy.new"
    chown -R root:wheel "$copy.new"
    chmod -R go-w "$copy.new"
    rm -rf "$copy"
    mv "$copy.new" "$copy"
    tmp=$(mktemp "$agent.XXXXXX")
    cp "$copy/Contents/Resources/$id.plist" "$tmp"
    plutil -replace EnvironmentVariables.BLOODVNC_OWNER_DATA -string "$data" "$tmp"
    chown root:wheel "$tmp"
    chmod 644 "$tmp"
    mv "$tmp" "$agent"
    echo "installed; starts the next time the login window appears"
    ;;
remove)
    rm -f "$agent"
    rm -rf "$copy"
    echo "removed"
    ;;
*) echo "usage: login-service.sh install|remove UID" >&2; exit 2 ;;
esac

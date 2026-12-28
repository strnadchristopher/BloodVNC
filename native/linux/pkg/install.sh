#!/bin/sh
# Installs BloodVNC for this user only, in ~/.local. No sudo. "./install.sh remove" undoes it.
set -eu
cd "$(dirname "$0")"
bin=$HOME/.local/bin; share=${XDG_DATA_HOME:-$HOME/.local/share}
app=$share/applications/bloodvnc.desktop; icon=$share/icons/hicolor/scalable/apps/bloodvnc.svg
if [ "${1:-}" = remove ]; then
    rm -f "$bin/bloodvnc" "$app" "$icon" "${XDG_CONFIG_HOME:-$HOME/.config}/autostart/bloodvnc.desktop"
    echo "Removed. Paired devices are still in $share/bloodvnc"
    exit
fi
mkdir -p "$bin" "$(dirname "$app")" "$(dirname "$icon")"
# Replace the file rather than write into it, so a running copy isn't disturbed.
cp bloodvnc "$bin/.bloodvnc.new" && chmod 755 "$bin/.bloodvnc.new" && mv -f "$bin/.bloodvnc.new" "$bin/bloodvnc"
sed "s|^Exec=.*|Exec=\"$bin/bloodvnc\"|" bloodvnc.desktop > "$app"
cp bloodvnc.svg "$icon"
echo "Installed $bin/bloodvnc"
case ":$PATH:" in *":$bin:"*) ;; *) echo "$bin isn't on your PATH; run it as $bin/bloodvnc" ;; esac

#!/bin/sh
# Installs BloodVNC for this user only, in ~/.local. No sudo. "./install.sh remove" undoes it.
set -eu
cd "$(dirname "$0")"
bin=$HOME/.local/bin; share=${XDG_DATA_HOME:-$HOME/.local/share}
app=$share/applications/bloodvnc.desktop; icon=$share/icons/hicolor/scalable/apps/bloodvnc.svg
if [ "${1:-}" = remove ]; then
    rm -f "$bin/bloodvnc" "$bin/bloodvnc-window" "$app" "$icon" "${XDG_CONFIG_HOME:-$HOME/.config}/autostart/bloodvnc.desktop"
    echo "Removed. Paired devices are still in $share/bloodvnc"
    exit
fi
mkdir -p "$bin" "$(dirname "$app")" "$(dirname "$icon")"
# Replace the file rather than write into it, so a running copy isn't disturbed.
for b in bloodvnc bloodvnc-window; do cp $b "$bin/.$b.new" && chmod 755 "$bin/.$b.new" && mv -f "$bin/.$b.new" "$bin/$b"; done
sed "s|^Exec=.*|Exec=\"$bin/bloodvnc-window\"|" bloodvnc.desktop > "$app"
cp bloodvnc.svg "$icon"
echo "Installed $bin/bloodvnc"
case ":$PATH:" in *":$bin:"*) ;; *) echo "$bin isn't on your PATH; run it as $bin/bloodvnc" ;; esac

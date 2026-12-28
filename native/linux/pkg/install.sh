#!/bin/sh
# Installs BloodVNC for this user only, in ~/.local. No sudo. "./install.sh remove" undoes it.
set -eu
cd "$(dirname "$0")"
bin=$HOME/.local/bin; share=${XDG_DATA_HOME:-$HOME/.local/share}
app=$share/applications/bloodvnc.desktop; icons=$share/icons/hicolor
# Desktops notice new icons when this folder changes.
fresh() { touch "$icons"; [ ! -f "$icons/icon-theme.cache" ] || gtk-update-icon-cache -qtf "$icons" 2>/dev/null || rm -f "$icons/icon-theme.cache"; }
if [ "${1:-}" = remove ]; then
    rm -f "$bin/bloodvnc" "$bin/bloodvnc-window" "$app" "$icons"/*/apps/bloodvnc.png "$icons"/*/apps/bloodvnc.svg "$icons"/symbolic/apps/bloodvnc*-symbolic.svg "${XDG_CONFIG_HOME:-$HOME/.config}/autostart/bloodvnc.desktop"
    [ ! -d "$icons" ] || fresh
    echo "Removed. Paired devices are still in $share/bloodvnc"
    exit
fi
mkdir -p "$bin" "$(dirname "$app")" "$icons"
# Replace the file rather than write into it, so a running copy isn't disturbed.
for b in bloodvnc bloodvnc-window; do cp $b "$bin/.$b.new" && chmod 755 "$bin/.$b.new" && mv -f "$bin/.$b.new" "$bin/$b"; done
sed "s|^Exec=.*|Exec=\"$bin/bloodvnc-window\"|" bloodvnc.desktop > "$app"
cp -r icons/. "$icons/"; fresh
echo "Installed $bin/bloodvnc"
case ":$PATH:" in *":$bin:"*) ;; *) echo "$bin isn't on your PATH; run it as $bin/bloodvnc" ;; esac

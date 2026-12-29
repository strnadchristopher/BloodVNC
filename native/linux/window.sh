#!/usr/bin/env bash
# Builds build/bin/bloodvnc-window, the app window. Blood's UI draws through wgpu-native v29, and Blood only lets a
# fetched package read system headers, so wgpu-native has to be installed under /usr/local (native/linux/pkg/Dockerfile
# does that; with only the static library there, the result needs no extra file).
set -euo pipefail
cd "$(dirname "$0")/../.."
[ -f /usr/local/include/webgpu/wgpu.h ] || { echo "wgpu-native v29 isn't in /usr/local; see native/linux/pkg/Dockerfile" >&2; exit 1; }
cc=$(mktemp); trap 'rm -f "$cc" "$cc.o"' EXIT; mkdir -p build/bin
${CC:-clang} -O2 -Wall -Wextra -Werror -c native/linux/wgpu_limits.c -o "$cc.o"
cat > "$cc" <<CC
#!/bin/sh
case " \$* " in *" -c "*|*" -E "*|*" --version "*|*" -v "*) ;; *) set -- "\$@" "$cc.o" -Wl,--wrap=wgpuAdapterRequestDevice ;; esac
exec ${CC:-clang} -DUI_LINUX_HAS_WGPU=1 $(pkg-config --cflags freetype2 harfbuzz fontconfig dbus-1 | tr '\n' ' ') -L/usr/local/lib "\$@"
CC
chmod 755 "$cc"
BLOOD_CC=$cc "${BLOOD_HOME:-$HOME/.local/blood-0.0.25}/blood" build bloodvnc.window.main --release -o build/bin/bloodvnc-window

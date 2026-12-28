#!/usr/bin/env bash
# Builds build/native/libbvnative.a for Linux: every host backend, the viewer, tray and codecs.
# BV_DEPS points at the output of codec/build-deps.sh (default build/deps/linux; built when missing).
set -euo pipefail
root=$(cd "$(dirname "$0")/../.." && pwd); cd "$root"
deps=${BV_DEPS:-$root/build/deps/linux}
[ -f "$deps/lib/libSDL3.a" ] && [ -f "$deps/lib/libavcodec.a" ] || native/linux/codec/build-deps.sh "$deps"
cc=${CC:-clang}; obj=$root/build/native/linux; out=$root/build/native/libbvnative.a
rm -rf "$obj"; mkdir -p "$obj"
flags=(-std=gnu11 -O2 -g -fPIC -fvisibility=hidden -Wall -Wextra -Werror=implicit-function-declaration -Wno-missing-field-initializers
  -Wno-unused-parameter -D_GNU_SOURCE -Inative/include -Inative/linux -Inative/linux/codec -I"$obj" -I"$deps/include"
  $(pkg-config --cflags xcb xkbcommon libdrm wayland-client libsystemd libpipewire-0.3))

grep -qs bv_hypr_host_open native/linux-hyprland/*.c native/linux-hyprland/src/*.c && flags+=(-DBV_HAVE_HYPR)
grep -qs bv_portal_host_open native/linux/portal/*.c && flags+=(-DBV_HAVE_PORTAL)

# Wayland protocol code, never the build machine's: older distributions lack some. wayland.xml as well, because its
# interface tables are data, which run-time stubs can't forward. SDL has tables of the same names, and only one of each
# is linked, so these come from SDL's own copy. An older one ends the viewer on newer desktops ("has no event").
sdl=$deps/src/sdl/wayland-protocols
for x in "$sdl/wayland.xml" native/linux/protocols/*.xml native/linux-hyprland/protocols/*.xml \
  "$sdl/xdg-shell.xml" "$sdl/xdg-output-unstable-v1.xml"; do
  [ -e "$x" ] || { echo "missing $x" >&2; exit 1; }; b=$(basename "$x" .xml)
  [ -e "$obj/$b-client.h" ] && continue
  [ "$(basename "$x")" = wayland.xml ] || wayland-scanner client-header "$x" "$obj/$b-client.h"; wayland-scanner private-code "$x" "$obj/$b-proto.c"
done
pids=()
for f in native/common/*.c native/linux/*.c native/linux/codec/bv_codec.c native/linux/x11/*.c native/linux/wlr/*.c native/linux/portal/*.c native/linux/login/*.c \
         native/linux-hyprland/*.c native/linux-hyprland/src/*.c "$obj"/*-proto.c; do
  [ -e "$f" ] || continue
  case $(basename "$f") in *_test.c|*_bench.c|test_*|probe*) continue ;; esac
  "$cc" "${flags[@]}" -c "$f" -o "$obj/$(echo "${f#"$root"/}" | tr / _).o" & pids+=($!)
done
for p in "${pids[@]}"; do wait "$p"; done

# Everything that isn't on every Linux machine is loaded at run time through generated stubs.
undefined=$obj/undefined.txt
nm -u "$obj"/*.o "$deps"/lib/lib{avcodec,avutil,swscale}.a 2>/dev/null | awk '{print $2}' | sort -u > "$undefined"
for n in va va-drm drm gbm xcb xcb-shm xcb-damage xcb-xfixes xcb-randr xcb-xtest xcb-xinput xkbcommon wayland-client systemd pipewire-0.3; do
  so=$("$cc" -print-file-name="lib$n.so"); id=${n//-/_}; id=${id%_0.3}
  soname=$(readelf -d "$so" | sed -n 's/.*SONAME.*\[\(.*\)\]/\1/p')
  [ -n "$soname" ] || { echo "lib$n: development package missing" >&2; exit 1; }
  mapfile -t syms < <(comm -12 "$undefined" <(nm -D --defined-only "$so" | awk '$2 ~ /^[TWi]$/ {print $3}' | sed 's/@.*//' | sort -u))
  native/linux/dlstubs.sh "$id" "$soname" "${syms[@]}" > "$obj/dl_$id.c"
  "$cc" -O2 -fPIC -c "$obj/dl_$id.c" -o "$obj/dl_$id.o"
done

rm -f "$out"; cp "$("$cc" -print-file-name=libstdc++.a)" "$obj/libstdcxx.a" # older versions of ar reject a + in a path
{ echo "CREATE $out"; for l in avcodec swscale avutil openh264 SDL3; do echo "ADDLIB $deps/lib/lib$l.a"; done
  echo "ADDLIB $obj/libstdcxx.a"; for o in "$obj"/*.o; do echo "ADDMOD $o"; done; echo SAVE; echo END; } | ar -M
ranlib "$out"; ls -la "$out"
echo "link with: -lm -ldl -lpthread"

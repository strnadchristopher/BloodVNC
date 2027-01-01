#!/usr/bin/env bash
# Builds the static libraries BloodVNC links on Linux: a minimal LGPL FFmpeg, OpenH264 (BSD) and SDL3 (zlib).
# Does nothing when PREFIX was already built by this same recipe.
# usage: build-deps.sh PREFIX [JOBS]
set -euo pipefail
prefix=$(realpath -m "${1:?usage: build-deps.sh PREFIX [JOBS]}"); jobs=${2:-$(nproc)}
FFMPEG=9.1 OPENH264=2.7.0 NVHDR=n13.0.19.1 SDL=3.4.22
here=$(cd "$(dirname "$0")" && pwd); src=$prefix/src
# Rebuilding empties lib and include, so never do that to a folder this script didn't make.
if [ -e "$prefix/lib" ] || [ -e "$prefix/include" ]; then
  [ -f "$prefix/recipe" ] || [ -f "$src/ffmpeg.tar.xz" ] || { echo "$prefix has libraries this script didn't build. Give it an empty folder." >&2; exit 1; }
fi
mkdir -p "$src"
recipe=$(cat "$here/build-deps.sh" "$here/deps.sha256" | sha256sum | cut -d' ' -f1)
[ "$(cat "$prefix/recipe" 2>/dev/null)" != "$recipe" ] || exit 0
cd "$src"; rm -rf ffmpeg openh264 nvhdr sdl sdl-build "$prefix"/{lib,include,recipe}
while read -r sum file; do [ ! -f "$file" ] || echo "$sum  $file" | sha256sum -c --status || rm "$file"; done < "$here/deps.sha256"
fetch() { [ -s "$2" ] || { curl -fsSL --retry 5 --retry-all-errors --connect-timeout 20 --speed-limit 50000 --speed-time 20 "$1" -o "$2.part" && mv "$2.part" "$2"; }; }
fetch "https://ffmpeg.org/releases/ffmpeg-$FFMPEG.tar.xz" ffmpeg.tar.xz
fetch "https://github.com/cisco/openh264/archive/refs/tags/v$OPENH264.tar.gz" openh264.tar.gz
fetch "https://github.com/FFmpeg/nv-codec-headers/archive/refs/tags/$NVHDR.tar.gz" nvhdr.tar.gz
fetch "https://github.com/libsdl-org/SDL/releases/download/release-$SDL/SDL3-$SDL.tar.gz" sdl.tar.gz
sha256sum -c "$here/deps.sha256"
for a in ffmpeg.tar.xz openh264.tar.gz nvhdr.tar.gz sdl.tar.gz; do d=${a%%.tar*}; [ -d "$d" ] || { mkdir "$d"; tar -xf "$a" -C "$d" --strip-components=1; }; done
make -C nvhdr PREFIX="$prefix" install >/dev/null
make -C openh264 -j"$jobs" BUILDTYPE=Release PREFIX="$prefix" install-static >openh264.log 2>&1 || { tail -20 openh264.log; exit 1; }
cmake -S sdl -B sdl-build -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$prefix" -DCMAKE_INSTALL_LIBDIR=lib \
  -DCMAKE_POSITION_INDEPENDENT_CODE=ON -DSDL_SHARED=OFF -DSDL_STATIC=ON -DSDL_TEST_LIBRARY=OFF -DSDL_AUDIO=OFF -DSDL_GPU=OFF \
  -DSDL_RENDER=OFF -DSDL_CAMERA=OFF -DSDL_JOYSTICK=OFF -DSDL_HAPTIC=OFF -DSDL_HIDAPI=OFF -DSDL_SENSOR=OFF -DSDL_POWER=OFF \
  -DSDL_DIALOG=OFF -DSDL_TRAY=OFF -DSDL_VULKAN=OFF -DSDL_KMSDRM=OFF -DSDL_X11_SHARED=ON -DSDL_WAYLAND_SHARED=ON -DSDL_LIBUDEV=OFF \
  -DSDL_IBUS=OFF >sdl.log 2>&1 || { tail -20 sdl.log; exit 1; }
cmake --build sdl-build -j"$jobs" --target install >>sdl.log 2>&1 || { tail -20 sdl.log; exit 1; }
cd ffmpeg
export PKG_CONFIG_PATH=$prefix/lib/pkgconfig
./configure --prefix="$prefix" --enable-static --disable-shared --enable-pic --disable-programs --disable-doc \
  --disable-autodetect --disable-everything --disable-avdevice --disable-avformat --disable-avfilter --disable-swresample \
  --disable-network --enable-swscale --enable-libdrm --enable-vaapi --enable-ffnvcodec --enable-nvenc --enable-nvdec --enable-cuda \
  --enable-libopenh264 --enable-encoder=h264_vaapi,hevc_vaapi,av1_vaapi,h264_nvenc,hevc_nvenc,av1_nvenc,libopenh264 \
  --enable-decoder=h264,hevc,av1 --enable-parser=h264,hevc,av1 \
  --enable-hwaccel=h264_vaapi,hevc_vaapi,av1_vaapi,h264_nvdec,hevc_nvdec,av1_nvdec \
  --enable-bsf=h264_metadata,hevc_metadata,av1_metadata,extract_extradata --pkg-config-flags=--static >configure.log 2>&1 || { tail -20 configure.log ffbuild/config.log; exit 1; }
grep -E '^License' configure.log
make -j"$jobs" >make.log 2>&1 || { grep -m5 -E 'error|Error' make.log; exit 1; }
make install >/dev/null
echo "$recipe" > "$prefix/recipe"
ls -la "$prefix"/lib/*.a

# Release builds happen on the oldest distribution we support, so the program runs on everything newer.
FROM ubuntu:22.04
# Blood needs Clang 19; Ubuntu 22.04 stops at 15, so it comes from the LLVM project's own archive.
RUN apt-get update -qq && apt-get install -y -qq --no-install-recommends ca-certificates curl >/dev/null \
 && curl -fsSL --retry 5 https://apt.llvm.org/llvm-snapshot.gpg.key -o /etc/apt/trusted.gpg.d/llvm.asc \
 && echo "deb http://apt.llvm.org/jammy/ llvm-toolchain-jammy-19 main" > /etc/apt/sources.list.d/llvm.list
RUN apt-get update -qq && DEBIAN_FRONTEND=noninteractive apt-get install -y -qq --no-install-recommends \
    ca-certificates curl git xz-utils unzip make cmake ninja-build nasm pkg-config python3 clang-19 lld-19 llvm-19 g++ zstd libarchive-tools \
    libva-dev libdrm-dev libgbm-dev libegl-dev libgles-dev libx11-dev libxext-dev libxcursor-dev libxi-dev libxrandr-dev libxfixes-dev \
    libxss-dev libxtst-dev libx11-xcb-dev libxcb1-dev libxcb-shm0-dev libxcb-damage0-dev libxcb-xfixes0-dev libxcb-randr0-dev libxcb-xtest0-dev \
    libxcb-xinput-dev libxkbcommon-dev libwayland-dev wayland-protocols libsystemd-dev libpipewire-0.3-dev libdecor-0-dev \
    libdbus-1-dev libfreetype-dev libharfbuzz-dev libfontconfig-dev libvulkan-dev libxkbcommon-x11-dev libxcb-cursor-dev libxcb-icccm4-dev libxcb-xkb-dev >/dev/null \
 && rm -rf /var/lib/apt/lists/*
ENV PATH=/usr/lib/llvm-19/bin:$PATH CC=clang HOME=/work
RUN case $(uname -m) in x86_64) h=95a4d90c071005a98d03eab348beaa6b07e16eb00d1dcdb9f8348f75eb97ec5a ;; aarch64) h=015fcdf1dbae82e614a783cc38017e5399ae0927a889fe9b69c9b664bc61b47a ;; *) exit 1 ;; esac \
    && curl -fsSL --max-time 120 --retry 5 --retry-all-errors https://github.com/gfx-rs/wgpu-native/releases/download/v29.0.1.1/wgpu-linux-$(uname -m)-release.zip -o /tmp/w.zip \
    && echo "$h  /tmp/w.zip" | sha256sum -c --quiet \
    && unzip -qo /tmp/w.zip 'include/*' lib/libwgpu_native.a -d /usr/local && chmod -R a+rX /usr/local && rm /tmp/w.zip

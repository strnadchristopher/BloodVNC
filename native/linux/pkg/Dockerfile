# Release builds happen on the oldest distribution we support, so the program runs on everything newer.
FROM ubuntu:24.04
RUN apt-get update -qq && DEBIAN_FRONTEND=noninteractive apt-get install -y -qq --no-install-recommends \
    ca-certificates curl git xz-utils unzip make cmake ninja-build nasm pkg-config python3 clang-19 lld-19 llvm-19 g++ zstd libarchive-tools \
    libva-dev libdrm-dev libgbm-dev libegl-dev libgles-dev libx11-dev libxext-dev libxcursor-dev libxi-dev libxrandr-dev libxfixes-dev \
    libxss-dev libxtst-dev libx11-xcb-dev libxcb1-dev libxcb-shm0-dev libxcb-damage0-dev libxcb-xfixes0-dev libxcb-randr0-dev libxcb-xtest0-dev \
    libxcb-xinput-dev libxkbcommon-dev libwayland-dev wayland-protocols libsystemd-dev libpipewire-0.3-dev libdecor-0-dev \
    libdbus-1-dev libfreetype-dev libharfbuzz-dev libfontconfig-dev libvulkan-dev libxkbcommon-x11-dev libxcb-cursor-dev libxcb-icccm4-dev libxcb-xkb-dev >/dev/null \
 && rm -rf /var/lib/apt/lists/*
ENV PATH=/usr/lib/llvm-19/bin:$PATH CC=clang HOME=/work
RUN curl -fsSL --retry 5 https://github.com/gfx-rs/wgpu-native/releases/download/v29.0.1.1/wgpu-linux-x86_64-release.zip -o /tmp/w.zip \
    && echo "95a4d90c071005a98d03eab348beaa6b07e16eb00d1dcdb9f8348f75eb97ec5a  /tmp/w.zip" | sha256sum -c --quiet \
    && unzip -qo /tmp/w.zip 'include/*' lib/libwgpu_native.a -d /usr/local && chmod -R a+rX /usr/local && rm /tmp/w.zip

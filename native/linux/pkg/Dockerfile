# Release builds happen on the oldest distribution we support, so the program runs on everything newer.
FROM ubuntu:24.04
RUN apt-get update -qq && DEBIAN_FRONTEND=noninteractive apt-get install -y -qq --no-install-recommends \
    ca-certificates curl git xz-utils make cmake ninja-build nasm pkg-config python3 clang-19 lld-19 llvm-19 g++ zstd libarchive-tools \
    libva-dev libdrm-dev libgbm-dev libegl-dev libgles-dev libx11-dev libxext-dev libxcursor-dev libxi-dev libxrandr-dev libxfixes-dev \
    libxss-dev libxtst-dev libx11-xcb-dev libxcb1-dev libxcb-shm0-dev libxcb-damage0-dev libxcb-xfixes0-dev libxcb-randr0-dev libxcb-xtest0-dev \
    libxcb-xinput-dev libxkbcommon-dev libwayland-dev wayland-protocols libsystemd-dev libpipewire-0.3-dev libdecor-0-dev >/dev/null \
 && rm -rf /var/lib/apt/lists/*
ENV PATH=/usr/lib/llvm-19/bin:$PATH CC=clang HOME=/work

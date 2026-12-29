#!/usr/bin/env bash
# Builds build/dist/ packages for this machine's processor: tar.gz (no sudo) and .deb, and on x86_64 an Arch .pkg.tar.zst.
#   native/linux/pkg/package.sh            in the build container (needs Docker and Blood 0.0.25)
#   native/linux/pkg/package.sh here       on this machine, for its own library versions
set -euo pipefail
cd "$(dirname "$0")/../../.."
version=$(tools/version.sh); here=native/linux/pkg; blood=${BLOOD_HOME:-$HOME/.local/blood-0.0.25}
if [ "${1:-}" != here ]; then
    docker build -q -t bloodvnc-build22 "$here" >/dev/null
    cache=${BV_CACHE:-$HOME/.cache/bloodvnc-release22}; mkdir -p "$cache"
    exec docker run --rm --user "$(id -u):$(id -g)" --cpus "${CPUS:-$(nproc)}" -e VERSION="$version" -e BV_DEPS=/work/deps -e JOBS="${CPUS:-$(nproc)}" \
        -v "$cache:/work" -v "$blood:/work/.local/blood-0.0.25:ro" -v "$PWD:/src" -w /src bloodvnc-build22 "$here/package.sh" here
fi
machine=$(uname -m)
case $machine in
    x86_64) deb=amd64 cpu=x86-64 ;;
    aarch64) deb=arm64 cpu=generic ;;
    *) echo "no packages for $machine" >&2; exit 1 ;;
esac
deps=${BV_DEPS:-build/deps/linux}
# Blood assumes AVX2, which many small PCs lack, and on arm64 Armv8.2, which a Raspberry Pi 4 lacks. The video code picks the fastest instructions when it runs, so nothing is lost.
export BLOOD_CPU=${BLOOD_CPU:-$cpu}
[ -f "$deps/lib/libavcodec.a" ] || native/linux/codec/build-deps.sh "$deps" "${JOBS:-$(nproc)}"
native/linux/build.sh
tools/deps.sh
"$blood/blood" pkg fetch
BLOOD_CC=${BLOOD_CC:-clang} tools/build.sh
native/linux/window.sh
dist=build/dist; name=bloodvnc-$version-linux-$machine; rm -rf "$dist/$name" "$dist/root"; mkdir -p "$dist/$name"
for b in bloodvnc bloodvnc-window; do strip -o "$dist/$name/$b" "build/bin/$b"; done
{ # what is linked into the two programs, with each project's own licence text
  section() { printf '\n======== %s\n\n' "$1"; }
  echo "BloodVNC includes the software below. FFmpeg is under the LGPL 2.1: its exact version, checksum and build steps are in"
  echo "native/linux/codec of the BloodVNC source, so you can rebuild BloodVNC with a changed FFmpeg."
  section "FFmpeg, https://ffmpeg.org"; cat "$deps/src/ffmpeg/COPYING.LGPLv2.1"
  section "OpenH264, https://github.com/cisco/openh264"; cat "$deps/src/openh264/LICENSE"
  section "SDL, https://libsdl.org"; cat "$deps/src/sdl/LICENSE.txt"
  section "libsodium, https://libsodium.org"; tar xzOf "$HOME"/.cache/bloodvnc-deps/libsodium-*.tar.gz --wildcards '*/LICENSE'
  section "wgpu-native, https://github.com/gfx-rs/wgpu-native (used under the MIT licence)"; cat "$here/wgpu-LICENSE"
  section "The Rust packages inside wgpu-native"; cat "$here/wgpu-rust-licenses.txt"
  section "Blood, https://github.com/anomalyco/blood"; cat "$blood"/{LICENSE,THIRD-PARTY-NOTICES.md,UNICODE-LICENSE.txt}
  section "Inter, https://github.com/rsms/inter (the lettering on the bar over a remote screen)"; cat third_party/Inter-OFL.txt
  section "Wayland protocol descriptions"; for x in native/linux/protocols/*.xml native/linux-hyprland/protocols/*.xml; do echo "$(basename "$x"):"; sed -n '/<copyright>/,/<\/copyright>/p' "$x" | sed '/copyright>/d'; done
} > "$dist/$name/THIRD-PARTY.txt"
cp -r "$here"/{icons,bloodvnc.desktop,install.sh} LICENSE "$dist/$name/"; chmod 755 "$dist/$name"/{bloodvnc,bloodvnc-window,install.sh}
[ ! -f THIRD_PARTY.md ] || cp THIRD_PARTY.md "$dist/$name/"
owner=(--owner=0 --group=0 --numeric-owner --sort=name)
tar -C "$dist" "${owner[@]}" -czf "$dist/$name.tar.gz" "$name"

root=$dist/root; mkdir -p "$root"
install -Dm755 -t "$root/usr/bin" "$dist/$name"/{bloodvnc,bloodvnc-window}
install -Dm644 "$here/bloodvnc.desktop" "$root/usr/share/applications/bloodvnc.desktop"
(cd "$here/icons" && find . -type f -exec install -Dm644 {} "$OLDPWD/$root/usr/share/icons/hicolor/{}" \;)
install -Dm644 -t "$root/usr/share/licenses/bloodvnc" LICENSE "$dist/$name/THIRD-PARTY.txt"
size=$(du -sk "$root" | cut -f1); glibc=$(objdump -T "$root"/usr/bin/* | grep -o 'GLIBC_2[0-9.]*' | sort -Vu | tail -1 | cut -d_ -f2)

# Arch, which has no arm64 version of its own
if [ "$machine" = x86_64 ]; then
printf '%s\n' "pkgname = bloodvnc" "pkgbase = bloodvnc" "pkgver = $version-1" "pkgdesc = See and control your other computers" \
    "url = https://github.com/strnadchristopher/BloodVNC" "builddate = $(date +%s)" "packager = BloodVNC" "size = $((size * 1024))" "arch = x86_64" \
    "license = MIT" "depend = glibc>=$glibc" "depend = gcc-libs" "depend = libxcb" "depend = libxkbcommon" "depend = libxkbcommon-x11" "depend = wayland" "depend = libglvnd" "depend = mesa" "depend = fontconfig" "depend = freetype2" "depend = harfbuzz" "depend = dbus" "depend = vulkan-icd-loader" "depend = vulkan-driver" "depend = ttf-font" "optdepend = libva: hardware video" "optdepend = pipewire: hosting on GNOME and KDE" > "$root/.PKGINFO"
cat > "$root/.INSTALL" <<'I'
# The optional login-screen service runs its own copy of the program: keep it current, and take it along on removal.
post_upgrade() { /usr/bin/bloodvnc --bv-service update || echo "warning: the BloodVNC login-screen service was not updated and may still run the old version. Try: sudo bloodvnc --bv-service update" >&2; }
pre_remove() { [ ! -f /etc/systemd/system/bloodvnc.service ] || /usr/bin/bloodvnc --bv-service remove || echo "warning: the BloodVNC login-screen service was not fully removed. Check: systemctl status bloodvnc.service" >&2; }
I
(cd "$root" && bsdtar --uid 0 --gid 0 --format=mtree --options='!all,use-set,type,uid,gid,mode,time,size,sha256,link' -czf .MTREE .PKGINFO .INSTALL usr \
    && bsdtar --uid 0 --gid 0 -cf - .MTREE .PKGINFO .INSTALL usr) | zstd -q -19 -f -o "$dist/bloodvnc-$version-1-x86_64.pkg.tar.zst"
rm "$root/.PKGINFO" "$root/.MTREE" "$root/.INSTALL"
fi

# Debian and Ubuntu
mkdir -p "$root/DEBIAN" "$root/usr/share/doc/bloodvnc"; mv "$root/usr/share/licenses/bloodvnc/LICENSE" "$root/usr/share/doc/bloodvnc/copyright"; mv "$root/usr/share/licenses/bloodvnc/THIRD-PARTY.txt" "$root/usr/share/doc/bloodvnc/"; rm -r "$root/usr/share/licenses"
printf '%s\n' "Package: bloodvnc" "Version: $version" "Architecture: $deb" "Maintainer: BloodVNC <noreply@github.com>" "Installed-Size: $size" \
    "Depends: libc6 (>= $glibc), libgcc-s1, libxcb1, libxcb-shm0, libxcb-damage0, libxcb-xfixes0, libxcb-randr0, libxcb-xtest0, libxcb-xinput0, libxkbcommon0, libxkbcommon-x11-0, libwayland-client0, libwayland-egl1, libwayland-cursor0, libegl1, libgles2, libgbm1, libfontconfig1, libfreetype6, libharfbuzz0b, libdbus-1-3, libvulkan1, mesa-vulkan-drivers | vulkan-icd" "Recommends: libva2, libva-drm2, libpipewire-0.3-0t64 | libpipewire-0.3-0" "Section: net" "Priority: optional" \
    "Homepage: https://github.com/strnadchristopher/BloodVNC" "Description: See and control your other computers" > "$root/DEBIAN/control"
cat > "$root/DEBIAN/postinst" <<'I'
#!/bin/sh
# The optional login-screen service runs its own copy of the program: keep it current.
[ "$1" != configure ] || /usr/bin/bloodvnc --bv-service update || echo "warning: the BloodVNC login-screen service was not updated and may still run the old version. Try: sudo bloodvnc --bv-service update" >&2
I
cat > "$root/DEBIAN/prerm" <<'I'
#!/bin/sh
[ "$1" != remove ] || [ ! -f /etc/systemd/system/bloodvnc.service ] || /usr/bin/bloodvnc --bv-service remove || echo "warning: the BloodVNC login-screen service was not fully removed. Check: systemctl status bloodvnc.service" >&2
I
chmod 755 "$root/DEBIAN/postinst" "$root/DEBIAN/prerm"
dpkg-deb -Zxz --root-owner-group --build "$root" "$dist/bloodvnc_${version}_$deb.deb" >/dev/null
rm -rf "$root" "$dist/$name"
files=("$name.tar.gz" "bloodvnc_${version}_$deb.deb"); [ "$machine" != x86_64 ] || files+=("bloodvnc-$version-1-x86_64.pkg.tar.zst")
(cd "$dist" && chmod 644 "${files[@]}" && sha256sum "${files[@]}" | tee "bloodvnc-$version-linux-$machine.sha256")
echo "needs glibc $glibc or newer"

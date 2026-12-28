#!/usr/bin/env bash
# Builds build/dist/ packages for Linux x86_64: tar.gz (no sudo), .deb and Arch .pkg.tar.zst.
#   VERSION=0.1.0 native/linux/pkg/package.sh            in the build container (needs Docker and Blood 0.0.25)
#   VERSION=0.1.0 native/linux/pkg/package.sh here       on this machine, for its own library versions
set -euo pipefail
cd "$(dirname "$0")/../../.."
version=${VERSION:-0.0.1}; here=native/linux/pkg; blood=${BLOOD_HOME:-$HOME/.local/blood-0.0.25}
if [ "${1:-}" != here ]; then
    docker build -q -t bloodvnc-build "$here" >/dev/null
    cache=${BV_CACHE:-$HOME/.cache/bloodvnc-release}; mkdir -p "$cache"
    exec docker run --rm --user "$(id -u):$(id -g)" --cpus "${CPUS:-$(nproc)}" -e VERSION="$version" -e BV_DEPS=/work/deps -e JOBS="${CPUS:-$(nproc)}" \
        -v "$cache:/work" -v "$blood:/work/.local/blood-0.0.25:ro" -v "$PWD:/src" -w /src bloodvnc-build "$here/package.sh" here
fi
deps=${BV_DEPS:-build/deps/linux}
[ -f "$deps/lib/libavcodec.a" ] || native/linux/codec/build-deps.sh "$deps" "${JOBS:-$(nproc)}"
native/linux/build.sh
tools/deps.sh
"$blood/blood" pkg fetch
BLOOD_CC=${BLOOD_CC:-clang} tools/build.sh
dist=build/dist; name=bloodvnc-$version-linux-x86_64; rm -rf "$dist/$name" "$dist/root"; mkdir -p "$dist/$name"
strip -o "$dist/$name/bloodvnc" build/bin/bloodvnc
cp "$here"/{bloodvnc.svg,bloodvnc.desktop,install.sh} LICENSE "$dist/$name/"; chmod 755 "$dist/$name"/{bloodvnc,install.sh}
[ ! -f THIRD_PARTY.md ] || cp THIRD_PARTY.md "$dist/$name/"
owner=(--owner=0 --group=0 --numeric-owner --sort=name)
tar -C "$dist" "${owner[@]}" -czf "$dist/$name.tar.gz" "$name"

root=$dist/root; mkdir -p "$root"
install -Dm755 "$dist/$name/bloodvnc" "$root/usr/bin/bloodvnc"
install -Dm644 "$here/bloodvnc.desktop" "$root/usr/share/applications/bloodvnc.desktop"
install -Dm644 "$here/bloodvnc.svg" "$root/usr/share/icons/hicolor/scalable/apps/bloodvnc.svg"
install -Dm644 LICENSE "$root/usr/share/licenses/bloodvnc/LICENSE"
size=$(du -sk "$root" | cut -f1); glibc=$(objdump -T "$root/usr/bin/bloodvnc" | grep -o 'GLIBC_2[0-9.]*' | sort -Vu | tail -1 | cut -d_ -f2)

# Arch
printf '%s\n' "pkgname = bloodvnc" "pkgbase = bloodvnc" "pkgver = $version-1" "pkgdesc = See and control your other computers" \
    "url = https://github.com/strnadchristopher/BloodVNC" "builddate = $(date +%s)" "packager = BloodVNC" "size = $((size * 1024))" "arch = x86_64" \
    "license = MIT" "depend = glibc>=$glibc" "depend = gcc-libs" "optdepend = libva: hardware video" "optdepend = pipewire: hosting on GNOME and KDE" > "$root/.PKGINFO"
(cd "$root" && bsdtar --uid 0 --gid 0 --format=mtree --options='!all,use-set,type,uid,gid,mode,time,size,sha256,link' -czf .MTREE .PKGINFO usr \
    && bsdtar --uid 0 --gid 0 -cf - .MTREE .PKGINFO usr) | zstd -q -19 -f -o "$dist/bloodvnc-$version-1-x86_64.pkg.tar.zst"
rm "$root/.PKGINFO" "$root/.MTREE"

# Debian and Ubuntu
mkdir -p "$root/DEBIAN" "$root/usr/share/doc/bloodvnc"; mv "$root/usr/share/licenses/bloodvnc/LICENSE" "$root/usr/share/doc/bloodvnc/copyright"; rm -r "$root/usr/share/licenses"
printf '%s\n' "Package: bloodvnc" "Version: $version" "Architecture: amd64" "Maintainer: BloodVNC <noreply@github.com>" "Installed-Size: $size" \
    "Depends: libc6 (>= $glibc), libgcc-s1" "Recommends: libva-drm2, libegl1, libxkbcommon0, libwayland-client0" "Section: net" "Priority: optional" \
    "Homepage: https://github.com/strnadchristopher/BloodVNC" "Description: See and control your other computers" > "$root/DEBIAN/control"
dpkg-deb -Zxz --root-owner-group --build "$root" "$dist/bloodvnc_${version}_amd64.deb" >/dev/null
rm -rf "$root" "$dist/$name"
(cd "$dist" && sha256sum "$name.tar.gz" "bloodvnc-$version-1-x86_64.pkg.tar.zst" "bloodvnc_${version}_amd64.deb" | tee "bloodvnc-$version-linux.sha256")
echo "needs glibc $glibc or newer"

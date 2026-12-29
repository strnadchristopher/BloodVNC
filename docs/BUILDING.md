# Building and releasing

Everything is built on 64-bit Linux, the Windows download included. The arm64 Linux packages are built on an arm64 Linux machine.

## You need

- **Blood 0.0.25** in `~/.local/blood-0.0.25`. The [release page](https://github.com/anomalyco/blood/releases/tag/v0.0.25) has `blood-0.0.25-linux-x86_64.tar.gz`, SHA-256 `0c5e90877eda2a174500dbe02f37b35b0c5e771a7e60919b3eb42cb517fd7e84`.
- **Linux packages:** Docker. The build runs in an Ubuntu 22.04 container, so the result works with glibc 2.35 and newer.
- **Linux arm64 packages:** an arm64 Linux machine or virtual machine you can run commands on, with Docker and `blood-0.0.25-linux-arm64.tar.gz` (SHA-256 `68a0dd09f4386ee8a39c4120857e015fc94afa1830ca98341bb7a0fb294b2249`) in its `~/.local/blood-0.0.25`. `tools/release.sh` reaches it through `BV_ARM64`, for example `BV_ARM64="ssh my-pi"`, and stops without it, so no release can leave arm64 out. For these packages alone, run `tools/linux-arm64.sh COMMIT DIR`.
- **Windows zip:** Clang 19, lld and llvm-lib 19, Python 3, and Microsoft's SDK laid out by [xwin](https://github.com/Jake-Shadle/xwin): `xwin --accept-license splat --output DIR`, then `export BVNC_WINSDK=DIR`.

The scripts download libsodium, FFmpeg, OpenH264, SDL and wgpu-native, and check each against a hash kept in this repository.

## Build

```sh
native/linux/pkg/package.sh      # build/dist: tar.gz, .deb and, on Intel and AMD, an Arch package

tools/build-windows.sh           # build/bin/*.exe
tools/package-windows.sh         # dist/BloodVNC-vVERSION-windows-x64.zip
```

## Test

The stub library stands in for a real screen, so these run anywhere:

```sh
export PATH=~/.local/blood-0.0.25:$PATH
native/stub/build.sh && tools/deps.sh && blood pkg fetch && tools/build.sh
blood test bloodvnc.core && blood test bloodvnc.window && blood test bloodvnc.ui
tools/e2e.sh
```

They don't touch real capture, video or input. Try the packages on real desktops too.

## Release

1. Set the version in `src/core/report.blood`, `src/app/package.blood` and `src/window/package.blood`. `tools/version.sh` stops the build if they differ.
2. Commit, then build every download from that commit:

   ```sh
   BV_ARM64="ssh ARM64-MACHINE" tools/release.sh COMMIT DIR
   ```

   It works from a clean export, so nothing uncommitted gets in. `DIR` then holds the Linux packages for Intel and AMD and for arm64, the Windows zip, the exact FFmpeg source and `SHA256SUMS`.
3. Test those files. If anything changes, start again from step 2 with a new commit.
4. Tag that same commit `vVERSION`, push it, and upload exactly those files.
5. Download them again from the release page and run `sha256sum -c SHA256SUMS`.

The files won't match byte for byte if you build them again, because packages record when they were made.

## Take a release back

1. Turn the release back into a draft. Its downloads disappear, but the tag stays.
2. Say what was wrong in the notes of the release that replaces it.
3. Fix it under a new version number. Never replace a file or move a tag under an old one, because people compare hashes.

Installing an older version over a newer one keeps the pairings: they are in `~/.local/share/bloodvnc` on Linux and `%LOCALAPPDATA%\BloodVNC` on Windows, outside the program.

# Source this to cross-build for Windows. BVNC_WINSDK is an xwin "splat" folder.
: "${BVNC_WINSDK:=$HOME/.cache/cargo-xwin/xwin}"
[ -d "$BVNC_WINSDK/crt/lib/x86_64" ] || { echo "set BVNC_WINSDK to an xwin splat folder" >&2; return 1 2>/dev/null || exit 1; }
export BVNC_WINSDK
export LIB="$BVNC_WINSDK/crt/lib/x86_64;$BVNC_WINSDK/sdk/lib/um/x86_64;$BVNC_WINSDK/sdk/lib/ucrt/x86_64"
export INCLUDE="$BVNC_WINSDK/crt/include;$BVNC_WINSDK/sdk/include/ucrt;$BVNC_WINSDK/sdk/include/um;$BVNC_WINSDK/sdk/include/shared;$BVNC_WINSDK/sdk/include/winrt"
: "${BVNC_CLANG:=$(command -v clang-19 || command -v clang)}"
: "${BVNC_LLVM_LIB:=$(command -v llvm-lib-19 || command -v llvm-lib)}"
export BVNC_CLANG BVNC_LLVM_LIB
# System libraries the native library needs, for src/core/package.blood's Windows Link.
export BVNC_WINLIBS="user32 gdi32 shell32 ole32 advapi32 dwmapi d3d11 dxgi dxguid mfuuid wmcodecdspuuid"
# Blood links the Visual C++ runtime as a DLL that a clean Windows lacks. This wrapper links it in.
export BLOOD_CC="$(cd "$(dirname "${BASH_SOURCE[0]:-$0}")" && pwd)/cc-static.sh"

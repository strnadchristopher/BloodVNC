#!/usr/bin/env bash
# Blood calls this instead of clang. It links the Visual C++ runtime into the program, so the download
# needs nothing installed. The C runtime itself (ucrtbase.dll) is part of Windows 10 and later.
args=()
for a in "$@"; do
  case "$a" in
    -lmsvcrt) args+=(-llibcmt -Wl,/NODEFAULTLIB:msvcrt -Wl,/NODEFAULTLIB:vcruntime -Wl,/NODEFAULTLIB:libucrt) ;;
    -lvcruntime) args+=(-llibvcruntime) ;;
    *) args+=("$a") ;;
  esac
done
exec "${BVNC_CLANG:-clang}" "${args[@]}"

// What the service takes over when it's installed, without installing it: servicetest FROM TO copies one folder
// to the other the way the install does. Everything but the AV1 setting must arrive.
#include "../service.cpp"
#include <stdio.h>

static bool there(const wchar_t *dir, const wchar_t *name) {
  wchar_t p[kPath];
  swprintf(p, kPath, L"%ls\\%ls", dir, name);
  return GetFileAttributesW(p) != INVALID_FILE_ATTRIBUTES;
}

int wmain(int argc, wchar_t **argv) {
  if (argc != 3) return 2;
  if (!there(argv[1], L"av1.share")) { puts("FROM has no AV1 setting to leave behind"); return 2; }
  copy_files(argv[1], argv[2]);
  wchar_t a[kPath];
  swprintf(a, kPath, L"%ls\\*", argv[1]);
  WIN32_FIND_DATAW f;
  HANDLE h = FindFirstFileW(a, &f);
  if (h == INVALID_HANDLE_VALUE) return 2;
  int bad = 0, copied = 0;
  do {
    if (f.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
    bool av1 = !wcsncmp(f.cFileName, L"av1.", 4), got = there(argv[2], f.cFileName);
    printf("%ls %s\n", f.cFileName, got ? "copied" : "left behind");
    if (av1 == got) bad = 1;
    copied += got;
  } while (FindNextFileW(h, &f));
  FindClose(h);
  puts(bad || !copied ? "FAIL" : "ok");
  return bad || !copied;
}

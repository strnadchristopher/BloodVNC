// Clipboard set, then a change by another program, then set again. Prints what each call returned.
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include "../../include/bloodvnc.h"
static DWORD WINAPI reader(void *) {
  static uint8_t b[4096];
  for (;;) { int32_t n = bv_clipboard_next(250, b, sizeof b); if (n) { printf("next %d: %.*s\n", n, n > 0 ? n : 0, b); fflush(stdout); } }
}
int main() {
  setvbuf(stdout, nullptr, _IONBF, 0);
  CreateThread(nullptr, 0, reader, nullptr, 0, nullptr);
  Sleep(500);
  for (int i = 0; i < 4; i++) {
    char t[32]; sprintf(t, "set number %d", i);
    printf("set %d -> %d\n", i, bv_clipboard_set((const uint8_t *)t, strlen(t)));
    Sleep(300);
    system("powershell -NoProfile -Command \"'clipboard is: ' + (Get-Clipboard -Raw)\"");
    if (i == 1) system("powershell -NoProfile -Command \"Set-Clipboard 'from another program'\"");
    Sleep(300);
  }
}

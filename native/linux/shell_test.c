/* Tray and clipboard on a private bus and display. Prints what happens; the script drives the other side. */
#include "bloodvnc.h"
#include <stdio.h>
#include <string.h>
int main(int c, char **a) {
  uint8_t b[4096]; int r;
  if (c > 1 && !strcmp(a[1], "clip")) {
    r = bv_clipboard_next(0, b, sizeof b); printf("ready %d\n", r); fflush(stdout); if (r < 0) return 1;
    r = bv_clipboard_next(4000, b, sizeof b); printf("got %d: %.*s\n", r, r > 0 ? r : 0, b); fflush(stdout);
    printf("set %d\n", bv_clipboard_set((const uint8_t *)"from bloodvnc \xe2\x82\xac", 17)); fflush(stdout);
    r = bv_clipboard_next(3000, b, sizeof b); printf("echo %d (want 0)\n", r); return 0;
  }
  printf("open %d\n", bv_shell_tray_open((const uint8_t *)"BloodVNC", 8));
  char j[512]; snprintf(j, sizeof j, "{\"status\":\"%s\",\"items\":[{\"id\":7,\"text\":\"Open \\\"BloodVNC\\\"\"},{\"id\":0},{\"id\":9,\"text\":\"Quit\"}]}", c > 1 ? a[1] : "connected");
  printf("set %d\n", bv_shell_tray_set((const uint8_t *)j, strlen(j))); fflush(stdout);
  for (int i = 0; i < 3; i++) { printf("chosen %d\n", bv_shell_tray_poll(5000)); fflush(stdout); }
  return bv_shell_tray_close();
}

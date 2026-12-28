/* Opens the host with no window of its own, waits for the person to answer the desktop's question, says what was allowed. */
#include "bloodvnc.h"
#include <stdio.h>
#include <unistd.h>
int main(void) {
  static uint8_t b[8192]; int n;
  if (bv_host_open() < 0) return 1;
  for (int i = 0; i < 120; i++) { usleep(250000); n = bv_host_sessions(b, sizeof b); if (n > 0 && n < 8000) { b[n] = 0; if (__builtin_strstr((char *)b, "active")) break; } }
  n = bv_host_input(0, &(bv_input){ .type = BV_IN_REL_MOVE, .x = 65536 }, 1);
  printf("%.120s\ninput %d\n", b, n); bv_host_close(); return 0;
}

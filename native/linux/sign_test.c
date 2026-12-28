/* sign_test W H PICTURE.bgra SECONDS: shows the sign, then takes it away and waits a second. */
#include "bloodvnc.h"
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
int32_t bv_host_sign(uint32_t w, uint32_t h, const uint8_t *bgra, size_t len);
int main(int c, char **v) {
  if (c < 5) return 2;
  uint32_t w = (uint32_t)atoi(v[1]), h = (uint32_t)atoi(v[2]); size_t len = (size_t)w * h * 4; uint8_t *p = malloc(len); char why[200] = "";
  FILE *f = fopen(v[3], "rb"); if (!f || fread(p, 1, len, f) != len) return 2;
  int bad = bv_host_sign(w, h, p, len - 1), off = bv_host_sign(0, 0, NULL, 0), r = bv_host_sign(w, h, p, len);
  if (r < 0) bv_last_error((uint8_t *)why, sizeof why - 1);
  printf("short picture %d, off while off %d, show %d %s\n", bad, off, r, why); fflush(stdout);
  for (int i = 0; r == 0 && i < 20; i++) if (bv_host_sign(w, h, p, len) < 0) { puts("showing it again failed"); return 1; }
  sleep((unsigned)atoi(v[4])); printf("off %d\n", bv_host_sign(0, 0, NULL, 0)); fflush(stdout); sleep(2);
  return r < 0;
}

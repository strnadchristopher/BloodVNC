/* Test helper: acts as a person at the current session. usage: keys_test text STRING | key HID... (held together) */
#include "bloodvnc.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void key(uint32_t hid, int down) { bv_host_input(0, &(bv_input){ .type = BV_IN_KEY, .code = hid, .value = down }, 1); usleep(15000); }
int main(int argc, char **argv) {
  if (argc < 3 || bv_host_open() < 0) return 1;
  usleep(200000);
  if (!strcmp(argv[1], "key")) {
    for (int i = 2; i < argc; i++) key((uint32_t)strtoul(argv[i], NULL, 0), 1);
    for (int i = argc - 1; i > 1; i--) key((uint32_t)strtoul(argv[i], NULL, 0), 0);
  } else for (const char *p = argv[2]; *p; p++) {
    uint32_t h = *p >= 'a' && *p <= 'z' ? 4 + (uint32_t)(*p - 'a') : *p >= '1' && *p <= '9' ? 30 + (uint32_t)(*p - '1') : *p == '0' ? 39 : *p == ' ' ? 44 : *p == '\n' ? 40 : 0;
    if (h) { key(h, 1); key(h, 0); }
  }
  usleep(200000); bv_host_close();
  return 0;
}

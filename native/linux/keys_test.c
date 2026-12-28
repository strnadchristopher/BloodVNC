/* Test helper: acts as a person at the current session. usage: keys_test text STRING | key HID... (held together) | click X Y (pixels)
 * | look DX DY N (relative steps) | shoot SECONDS (W held, two clicks) */
#include "bloodvnc.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static void key(uint32_t hid, int down) { bv_host_input(0, &(bv_input){ .type = BV_IN_KEY, .code = hid, .value = down }, 1); usleep(15000); }
int main(int argc, char **argv) {
  if (argc < 3 || bv_host_open() < 0) return 1;
  usleep(200000);
  if (!strcmp(argv[1], "click") && argc > 3) {
    /* Absolute moves need a stream, so go to the corner and out from there. */
    bv_input e = { .type = BV_IN_REL_MOVE, .x = -(10000 << 16), .y = -(10000 << 16) };
    bv_host_input(0, &e, 1); usleep(150000);
    e.x = atoi(argv[2]) << 16; e.y = atoi(argv[3]) << 16;
    bv_host_input(0, &e, 1); usleep(150000);
    e.type = BV_IN_BUTTON; e.code = 1;
    for (e.value = 1; e.value >= 0; e.value--) { bv_host_input(0, &e, 1); usleep(80000); }
  } else if (!strcmp(argv[1], "look") && argc > 4) {
    bv_input e = { .type = BV_IN_REL_MOVE, .x = atoi(argv[2]) * 65536, .y = atoi(argv[3]) * 65536 };
    for (int i = atoi(argv[4]); i > 0; i--) { bv_host_input(0, &e, 1); usleep(4000); }
  } else if (!strcmp(argv[1], "shoot")) { /* hold W, click twice, let go only of the button */
    key(26, 1); bv_input e = { .type = BV_IN_BUTTON, .code = 1, .flags = BV_IN_NO_POS };
    for (int i = 0; i < 4; i++) { e.value = !(i & 1); bv_host_input(0, &e, 1); usleep(60000); }
    sleep(argc > 2 ? (unsigned)atoi(argv[2]) : 1); key(26, 0);
  } else if (!strcmp(argv[1], "key")) {
    for (int i = 2; i < argc; i++) key((uint32_t)strtoul(argv[i], NULL, 0), 1);
    for (int i = argc - 1; i > 1; i--) key((uint32_t)strtoul(argv[i], NULL, 0), 0);
  } else for (const char *p = argv[2]; *p; p++) {
    uint32_t h = *p >= 'a' && *p <= 'z' ? 4 + (uint32_t)(*p - 'a') : *p >= '1' && *p <= '9' ? 30 + (uint32_t)(*p - '1') : *p == '0' ? 39 : *p == ' ' ? 44 : *p == '\n' ? 40 : 0;
    if (h) { key(h, 1); key(h, 0); }
  }
  usleep(200000); bv_host_close();
  return 0;
}

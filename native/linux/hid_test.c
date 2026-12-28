#include "bv_linux.h"
#include <linux/input-event-codes.h>
#include <stdio.h>
int main(void) {
  static const int t[][2] = { {4,KEY_A},{29,KEY_Z},{30,KEY_1},{39,KEY_0},{40,KEY_ENTER},{41,KEY_ESC},{42,KEY_BACKSPACE},{43,KEY_TAB},{44,KEY_SPACE},{45,KEY_MINUS},{49,KEY_BACKSLASH},
    {51,KEY_SEMICOLON},{53,KEY_GRAVE},{56,KEY_SLASH},{57,KEY_CAPSLOCK},{58,KEY_F1},{69,KEY_F12},{70,KEY_SYSRQ},{71,KEY_SCROLLLOCK},{72,KEY_PAUSE},{73,KEY_INSERT},{74,KEY_HOME},{75,KEY_PAGEUP},{76,KEY_DELETE},{77,KEY_END},{78,KEY_PAGEDOWN},
    {79,KEY_RIGHT},{80,KEY_LEFT},{81,KEY_DOWN},{82,KEY_UP},{83,KEY_NUMLOCK},{84,KEY_KPSLASH},{88,KEY_KPENTER},{89,KEY_KP1},{98,KEY_KP0},{99,KEY_KPDOT},{100,KEY_102ND},{101,KEY_COMPOSE},{104,KEY_F13},{115,KEY_F24},
    {127,KEY_MUTE},{128,KEY_VOLUMEUP},{129,KEY_VOLUMEDOWN},{135,KEY_RO},{136,KEY_KATAKANAHIRAGANA},{137,KEY_YEN},{138,KEY_HENKAN},{139,KEY_MUHENKAN},{144,KEY_HANGEUL},{145,KEY_HANJA},{224,KEY_LEFTCTRL},{225,KEY_LEFTSHIFT},{226,KEY_LEFTALT},{227,KEY_LEFTMETA},{228,KEY_RIGHTCTRL},{229,KEY_RIGHTSHIFT},{230,KEY_RIGHTALT},{231,KEY_RIGHTMETA} };
  int bad = 0;
  for (unsigned i = 0; i < sizeof t / sizeof *t; i++) if ((int)bv_hid_to_evdev(t[i][0]) != t[i][1]) { printf("hid %d: got %u want %d\n", t[i][0], bv_hid_to_evdev(t[i][0]), t[i][1]); bad++; }
  printf("%d wrong\n", bad); return bad != 0;
}

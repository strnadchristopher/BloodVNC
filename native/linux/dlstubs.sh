#!/usr/bin/env bash
# Writes C that loads a shared library at run time, so a machine without it still starts BloodVNC.
# usage: dlstubs.sh NAME SONAME SYMBOL... > out.c
# The program links against the generated symbols; bv_dl_NAME() returns 1 once the library is loaded.
set -euo pipefail
name=$1 so=$2; shift 2
cat <<C
#include <dlfcn.h>
#include <pthread.h>
__attribute__((visibility("hidden"))) void *bv_dl_tab_$name[$#];
static const char *const names[] = {$(printf '"%s",' "$@")};
static int ok; static pthread_once_t once = PTHREAD_ONCE_INIT;
static void load(void) {
  void *h = dlopen("$so", RTLD_NOW | RTLD_LOCAL);
  if (!h) return;
  for (int i = 0; i < $#; i++) if (!(bv_dl_tab_$name[i] = dlsym(h, names[i]))) return;
  ok = 1;
}
int bv_dl_$name(void) { pthread_once(&once, load); return ok; }
#if defined(__x86_64__)
#define STUB(sym, off) __asm__(".text\n.globl " sym "\n.hidden " sym "\n.type " sym ",@function\n" sym ":\n jmp *bv_dl_tab_$name+" off "(%rip)\n");
#elif defined(__aarch64__)
#define STUB(sym, off) __asm__(".text\n.globl " sym "\n.hidden " sym "\n.type " sym ",%function\n" sym ":\n adrp x16, bv_dl_tab_$name+" off "\n ldr x16, [x16, #:lo12:bv_dl_tab_$name+" off "]\n br x16\n");
#endif
C
i=0; for s in "$@"; do echo "STUB(\"$s\", \"$((i * 8))\")"; i=$((i + 1)); done

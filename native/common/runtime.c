/* Blood sizes its thread pool from the CPU count, and a native call that waits holds its thread.
 * A session has about ten such calls, so give the pool room before the runtime starts. */
#include <stdint.h>
#include <stdlib.h>
#ifdef _WIN32
/* _putenv_s, not SetEnvironmentVariable: Blood reads getenv, which has already copied the environment. */
static void __cdecl widen(void) {
  if (!getenv("BLOOD_THREADS")) _putenv_s("BLOOD_THREADS", "48");
}
#pragma section(".CRT$XCB", read)
__declspec(allocate(".CRT$XCB")) void(__cdecl *const bv_widen)(void) = widen;
#pragma comment(linker, "/include:bv_widen")
#else
__attribute__((constructor)) static void widen(void) { setenv("BLOOD_THREADS", "48", 0); }
#endif
/* Referenced from Blood, so the linker keeps this file. */
int32_t bv_runtime(void) { return 1; }

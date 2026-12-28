/* Blood sizes its thread pool from the CPU count, and a native call that waits holds its thread.
 * A session has about ten such calls, so give the pool room before the runtime starts. */
#include <stddef.h>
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
/* Used only when the platform library has no bv_host_features of its own. */
int32_t bv_no_features(uint64_t stream) { (void)stream; return 0; }
#pragma comment(linker, "/alternatename:bv_host_features=bv_no_features")
int32_t bv_no_sign(uint32_t w, uint32_t h, const uint8_t *p, size_t n) { (void)w; (void)h; (void)p; (void)n; return -1; }
#pragma comment(linker, "/alternatename:bv_host_sign=bv_no_sign")
#else
__attribute__((constructor)) static void widen(void) { setenv("BLOOD_THREADS", "48", 0); }
/* Used only when the platform library has no bv_host_features of its own. */
__attribute__((weak, visibility("default"))) int32_t bv_host_features(uint64_t stream) { (void)stream; return 0; }
__attribute__((weak, visibility("default"))) int32_t bv_host_sign(uint32_t w, uint32_t h, const uint8_t *p, size_t n) { (void)w; (void)h; (void)p; (void)n; return -1; }
#endif
/* Referenced from Blood, so the linker keeps this file. */
int32_t bv_runtime(void) { return 1; }

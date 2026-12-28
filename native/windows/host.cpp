// HOST for Windows: not written yet. Every call says so.
#include "common.h"

static int32_t none() { return bvw_fail(BV_E_UNSUPPORTED, "sharing this Windows computer isn't built yet"); }

extern "C" {
int32_t bv_host_open(void) { return none(); }
void bv_host_close(void) {}
int32_t bv_host_sessions(uint8_t *, size_t) { return none(); }
int32_t bv_host_sessions_wait(uint32_t) { return none(); }
int32_t bv_host_stream_start(const bv_stream_config *, uint64_t *) { return none(); }
int32_t bv_host_stream_next(uint64_t, uint32_t, bv_frame *, uint8_t *, size_t) { return none(); }
int32_t bv_host_stream_recover(uint64_t, uint64_t) { return none(); }
int32_t bv_host_stream_tune(uint64_t, uint32_t, uint32_t) { return none(); }
int32_t bv_host_stream_stop(uint64_t) { return none(); }
int32_t bv_host_cursor(uint64_t, uint32_t, uint64_t, bv_cursor *, uint8_t *, size_t) { return none(); }
int32_t bv_host_input(uint64_t, const bv_input *, size_t) { return none(); }
int32_t bv_host_presence(const uint8_t *, size_t) { return none(); }
int32_t bv_shell_service(int32_t action) { return action ? none() : 0; }
}

// Drives the real encoder, decoder and hidden viewer with drawn frames. Needs no desktop session or approvals.
//   native/macos/build.sh && native/macos/tests/run.sh
#import "../bv_mac.h"
#include "../../common/av1_probe.h"
#import <VideoToolbox/VideoToolbox.h>
#include <math.h>
#include <sys/resource.h>

static int g_bad;
#define CHECK(c, ...) do { if (!(c)) { g_bad++; printf("FAIL line %d: ", __LINE__); printf(__VA_ARGS__); puts(""); } } while (0)

static CVPixelBufferRef frame(int w, int h, int n) {
    CVPixelBufferRef pb = NULL;
    NSDictionary *a = @{(id)kCVPixelBufferIOSurfacePropertiesKey: @{}, (id)kCVPixelBufferMetalCompatibilityKey: @YES};
    CVPixelBufferCreate(NULL, w, h, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, (__bridge CFDictionaryRef)a, &pb);
    CVPixelBufferLockBaseAddress(pb, 0);
    uint8_t *y = CVPixelBufferGetBaseAddressOfPlane(pb, 0), *c = CVPixelBufferGetBaseAddressOfPlane(pb, 1);
    size_t yr = CVPixelBufferGetBytesPerRowOfPlane(pb, 0), cr = CVPixelBufferGetBytesPerRowOfPlane(pb, 1);
    for (int j = 0; j < h; j++) for (int i = 0; i < w; i++) {
        int s = j + n * 3;
        uint32_t g = (uint32_t)(s / 24 * 4099 + i / 12) * 2654435761u;
        bool ink = s % 24 < 14 && i % 12 < 9 && (g >> 29) > 1 && ((g >> ((s % 24) / 3 * 3 + (i % 12) / 3)) & 1);
        y[j * yr + i] = ink ? 220 : 30;
    }
    for (int j = 0; j < h / 2; j++) for (int i = 0; i < w / 2; i++) c[j * cr + i * 2] = (uint8_t)(110 + 36 * i * 2 / w), c[j * cr + i * 2 + 1] = 128;
    CVPixelBufferUnlockBaseAddress(pb, 0);
    return pb;
}

static double luma_psnr(CVPixelBufferRef a, CVPixelBufferRef b) {
    CVPixelBufferLockBaseAddress(a, 1);
    CVPixelBufferLockBaseAddress(b, 1);
    size_t w = CVPixelBufferGetWidth(a), h = CVPixelBufferGetHeight(a);
    double se = 0;
    for (size_t j = 0; j < h; j++) {
        const uint8_t *p = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(a, 0) + j * CVPixelBufferGetBytesPerRowOfPlane(a, 0);
        const uint8_t *q = (uint8_t *)CVPixelBufferGetBaseAddressOfPlane(b, 0) + j * CVPixelBufferGetBytesPerRowOfPlane(b, 0);
        for (size_t i = 0; i < w; i++) { double d = (double)p[i] - q[i]; se += d * d; }
    }
    CVPixelBufferUnlockBaseAddress(b, 1);
    CVPixelBufferUnlockBaseAddress(a, 1);
    return se > 0 ? 10 * log10(255.0 * 255 * w * h / se) : 99;
}

static int cmp(const void *a, const void *b) { double d = *(double *)a - *(double *)b; return d < 0 ? -1 : d > 0; }
static void line(const char *name, double *v, int n) {
    qsort(v, n, sizeof *v, cmp);
    printf("  %-26s p50 %6.2f  p99 %6.2f  max %6.2f ms\n", name, v[n / 2], v[n * 99 / 100], v[n - 1]);
}

static void codec_test(uint32_t codec, int w, int h) {
    const char *name = codec == BV_CODEC_HEVC ? "hevc" : "h264";
    BVEncoder *enc = [[BVEncoder alloc] initWithWidth:w height:h codec:codec fps:60 kbps:0];
    BVDecoder *dec = [BVDecoder new];
    CHECK(enc, "%s encoder", name);
    if (!enc) return;
    CVPixelBufferRef src[30];
    for (int i = 0; i < 30; i++) src[i] = frame(w, h, i);
    double worst = 99;
    bv_frame f = {0};
    int32_t st;
    for (int i = 0; i < 60; i++) @autoreleasepool {
        NSData *d = [enc encode:src[i % 30] info:&f];
        CHECK(d && f.id == (uint64_t)i + 1 && f.width == (uint32_t)w && f.height == (uint32_t)h, "%s frame %d", name, i);
        CHECK(((f.flags & BV_FRAME_KEY) != 0) == (i == 0), "%s frame %d key flag %u", name, i, f.flags);
        CVPixelBufferRef out = [dec decode:d.bytes length:d.length info:&f status:&st];
        CHECK(out, "%s decode %d gave %d", name, i, st);
        if (out) worst = MIN(worst, luma_psnr(src[i % 30], out)), CVPixelBufferRelease(out);
        usleep(4000);
    }
    CHECK(worst > 32, "%s worst luma PSNR %.1f dB", name, worst);

    // Lose three frames. The next must be refused; recovery must decode from what the client still has.
    uint64_t good = f.id;
    for (int i = 0; i < 3; i++) [enc encode:src[i] info:&f];
    NSData *d = [enc encode:src[3] info:&f];
    CVPixelBufferRef out = [dec decode:d.bytes length:d.length info:&f status:&st];
    CHECK(!out && st == BV_E_AGAIN, "%s accepted a frame with a missing reference (%d)", name, st);
    if (out) CVPixelBufferRelease(out);
    [enc recoverFrom:good];
    d = [enc encode:src[4] info:&f];
    bool viaKey = (f.flags & BV_FRAME_KEY) != 0;
    size_t bytes = d.length;
    out = [dec decode:d.bytes length:d.length info:&f status:&st];
    double q = out ? luma_psnr(src[4], out) : 0;
    CHECK(out && q > 30, "%s recovery gave %d, %.1f dB", name, st, q);
    if (out) CVPixelBufferRelease(out);
    printf("%s %dx%d: 60 frames decoded, worst luma PSNR %.1f dB; recovered with a %s of %zu KB at %.1f dB\n", name, w, h, worst,
           viaKey ? "key frame" : "long-term reference", bytes / 1024, q);

    // Asking again from the same frame must give a key frame, or a client could loop.
    [enc recoverFrom:good];
    d = [enc encode:src[6] info:&f];
    CHECK(f.flags & BV_FRAME_KEY, "%s second recovery wasn't a key frame", name);
    out = [dec decode:d.bytes length:d.length info:&f status:&st];
    if (out) CVPixelBufferRelease(out);
    // Later losses must never refer to a frame lost in an earlier one.
    uint64_t have = f.id;
    for (int round = 0; round < 20; round++) {
        for (int i = 0; i < 1 + round % 5; i++) [enc encode:src[i] info:&f];
        [enc recoverFrom:have];
        for (int i = 0; i < 1 + round % 3; i++) {
            d = [enc encode:src[(round + i) % 30] info:&f];
            out = [dec decode:d.bytes length:d.length info:&f status:&st];
            uint8_t why[200];
            int32_t wn = out ? 0 : bv_last_error(why, sizeof why);
            CHECK(out, "%s round %d frame %d id %llu ref %u key %u gave %d %.*s", name, round, i, f.id, f.ref_id_lo, f.flags & BV_FRAME_KEY, st, wn, why);
            if (out) have = f.id, CVPixelBufferRelease(out);
        }
    }

    // Garbage and truncation must fail cleanly.
    bv_frame bad = f;
    bad.flags = 0, bad.ref_id_lo = 0;
    uint8_t junk[64];
    memset(junk, 0xA5, sizeof junk);
    out = [dec decode:junk length:sizeof junk info:&bad status:&st];
    CHECK(!out && st < 0, "%s accepted junk", name);
    [enc recoverFrom:0];
    d = [enc encode:src[5] info:&f];
    CHECK(f.flags & BV_FRAME_KEY, "%s key on request", name);
    out = [dec decode:d.bytes length:d.length info:&f status:&st];
    CHECK(out, "%s key frame after junk gave %d", name, st);
    if (out) CVPixelBufferRelease(out);
    for (int i = 0; i < 30; i++) CVPixelBufferRelease(src[i]);
    [enc invalidate];
    [dec invalidate];
}

// Headers of a 4096x4096 picture of which only 640x360 is visible.
static const uint8_t kCropH264[] = {0x00, 0x00, 0x00, 0x01, 0x67, 0x42, 0xc0, 0x3c, 0xda, 0x00, 0x40, 0x00, 0x20, 0x1e, 0x00, 0x6c, 0x18, 0x01, 0xd3, 0x70, 0x11, 0x00, 0x00, 0x03, 0x00, 0x01, 0x00, 0x00, 0x03, 0x00, 0x14, 0x0f, 0x08, 0x04, 0x2a, 0x00, 0x00, 0x00, 0x01, 0x68, 0xce, 0x0f, 0xc8, 0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x84, 0x00};
static const uint8_t kCropHEVC[] = {0x00, 0x00, 0x00, 0x01, 0x40, 0x01, 0x0c, 0x01, 0xff, 0xff, 0x01, 0x60, 0x00, 0x00, 0x03, 0x00, 0x90, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0xb4, 0x95, 0x98, 0x09, 0x00, 0x00, 0x00, 0x01, 0x42, 0x01, 0x01, 0x01, 0x60, 0x00, 0x00, 0x03, 0x00, 0x90, 0x00, 0x00, 0x03, 0x00, 0x00, 0x03, 0x00, 0xb4, 0xa0, 0x00, 0x80, 0x08, 0x00, 0x40, 0x07, 0x00, 0x36, 0x0c, 0x00, 0xe9, 0xb9, 0x65, 0x66, 0x92, 0x4c, 0xaf, 0x01, 0x68, 0x08, 0x00, 0x00, 0x03, 0x00, 0x08, 0x00, 0x00, 0x03, 0x00, 0x50, 0x40, 0x00, 0x00, 0x00, 0x01, 0x44, 0x01, 0xc1, 0x72, 0xb4, 0x62, 0x40, 0x00, 0x00, 0x00, 0x01, 0x26, 0x01, 0xaf, 0x00};

// AV1 has no encoder here, so this uses one fixed picture. Macs without AV1 hardware must not offer it.
static void av1_test(void) {
    BVDecoder *dec = [BVDecoder new];
    bv_frame f = {.id = 1, .width = BV_AV1_PROBE_W, .height = BV_AV1_PROBE_H, .codec = BV_CODEC_AV1, .flags = BV_FRAME_KEY};
    uint32_t lies[][2] = {{640, 360}, {192, 256}, {256, 192}, {258, 256}, {0, 0}, {UINT32_MAX, UINT32_MAX}};
    int32_t st = 0;
    CHECK(!(bv_view_codecs() & BV_CODEC_AV1), "AV1 offered while it is off");
    bv_view_allow_av1(1);
    bool hw = VTIsHardwareDecodeSupported(kCMVideoCodecType_AV1), offered = (bv_view_codecs() & BV_CODEC_AV1) != 0;
    CHECK(!offered || hw, "AV1 offered without hardware");
    int shown = 0;
    for (size_t i = 0; i <= sizeof lies / sizeof *lies; i++) {
        CVPixelBufferRef out = [dec decode:bv_av1_probe length:sizeof bv_av1_probe info:&f status:&st];
        CHECK(out || !offered, "honest AV1 picture %zu gave %d", i, st);
        if (out) shown++, CVPixelBufferRelease(out);
        if (i == sizeof lies / sizeof *lies) break;
        bv_frame lie = f;
        lie.width = lies[i][0], lie.height = lies[i][1];
        out = [dec decode:bv_av1_probe length:sizeof bv_av1_probe info:&lie status:&st];
        CHECK(!out && st == BV_E_INVALID, "AV1 announced as %ux%u gave %d", lie.width, lie.height, st);
        if (out) CVPixelBufferRelease(out);
    }
    for (size_t n = 1; n < sizeof bv_av1_probe; n++) {  // cut short anywhere
        uint8_t *cut = malloc(n);
        memcpy(cut, bv_av1_probe, n);
        CVPixelBufferRef out = [dec decode:cut length:n info:&f status:&st];
        CHECK(!out, "AV1 cut to %zu bytes was shown", n);
        if (out) CVPixelBufferRelease(out);
        free(cut);
    }
    printf("av1: hardware %s, offered %s, honest pictures shown %d of 7 (last status %d)\n", hw ? "yes" : "no", offered ? "yes" : "no", shown, st);
    [dec invalidate];
}

static bool refused_for_size(BVDecoder *dec, const uint8_t *p, size_t n, bv_frame *f) {
    int32_t st = 0;
    CVPixelBufferRef out = [dec decode:p length:n info:f status:&st];
    if (out) CVPixelBufferRelease(out);
    uint8_t why[200] = {0};
    bv_last_error(why, sizeof why - 1);
    return !out && st == BV_E_INVALID && strstr((char *)why, "announced");
}

// A picture must have the size its frame header gives, or it is refused before the decoder sees it.
static void size_test(uint32_t codec, int w, int h) {
    BVEncoder *enc = [[BVEncoder alloc] initWithWidth:w height:h codec:codec fps:60 kbps:0];
    BVDecoder *dec = [BVDecoder new];
    CVPixelBufferRef a = frame(w, h, 0), b = frame(w, h, 1);
    bv_frame f = {0}, g = {0};
    NSData *key = [enc encode:a info:&f], *next = [enc encode:b info:&g];
    int32_t st;
    uint32_t lies[][2] = {{640, 360}, {w - 64, h}, {w, h - 64}, {w + 2, h}, {w, h + 2}, {0, 0}, {UINT32_MAX, UINT32_MAX}, {h, w}};
    for (size_t i = 0; i < sizeof lies / sizeof *lies; i++) {
        bv_frame lie = f;
        lie.width = lies[i][0], lie.height = lies[i][1];
        CHECK(refused_for_size(dec, key.bytes, key.length, &lie), "%dx%d passed as %ux%u", w, h, lie.width, lie.height);
        CVPixelBufferRef out = [dec decode:next.bytes length:next.length info:&g status:&st];
        CHECK(!out && st == BV_E_AGAIN, "a picture after a refused one gave %d", st);
        if (out) CVPixelBufferRelease(out);
    }
    CVPixelBufferRef out = [dec decode:key.bytes length:key.length info:&f status:&st];
    CHECK(out, "the honest key frame gave %d", st);
    if (out) CVPixelBufferRelease(out);
    bv_frame lie = g;
    lie.width = 640, lie.height = 360;
    CHECK(refused_for_size(dec, next.bytes, next.length, &lie), "a later picture passed with a false size");
    out = [dec decode:key.bytes length:key.length info:&f status:&st];
    CHECK(out, "no way back after a refusal: %d", st);
    if (out) CVPixelBufferRelease(out);

    const uint8_t *crop = codec == BV_CODEC_HEVC ? kCropHEVC : kCropH264;
    size_t n = codec == BV_CODEC_HEVC ? sizeof kCropHEVC : sizeof kCropH264;
    bv_frame c = {.id = 1, .width = 640, .height = 360, .codec = codec, .flags = BV_FRAME_KEY};
    CHECK(refused_for_size(dec, crop, n, &c), "a cropped 4096x4096 picture passed as 640x360");
    printf("%s %dx%d: false sizes refused, honest pictures decode again afterwards\n", codec == BV_CODEC_HEVC ? "hevc" : "h264", w, h);
    CVPixelBufferRelease(a);
    CVPixelBufferRelease(b);
    [enc invalidate];
    [dec invalidate];
}

static void view_test(uint32_t codec, int w, int h, int n) {
    uint64_t v = 0;
    bv_view_config c = {.width = (uint32_t)w, .height = (uint32_t)h, .codec = codec, .flags = BV_VIEW_HIDDEN};
    int32_t r = bv_view_open(&c, (const uint8_t *)"test", 4, &v);
    uint8_t msg[256];
    int32_t m = r < 0 ? bv_last_error(msg, sizeof msg) : 0;
    CHECK(r == 0, "view open %d %.*s", r, m, msg);
    if (r) return;
    BVEncoder *enc = [[BVEncoder alloc] initWithWidth:w height:h codec:codec fps:60 kbps:0];
    CVPixelBufferRef src[30];
    for (int i = 0; i < 30; i++) src[i] = frame(w, h, i);
    double *e = calloc(n, sizeof *e), *d = calloc(n, sizeof *d), *p = calloc(n, sizeof *p);
    uint8_t dot[16 * 16 * 4];
    memset(dot, 0x80, sizeof dot);
    CHECK(!bv_view_overlay(v, 8, 8, 16, 16, dot, sizeof dot), "overlay");
    CHECK(bv_view_overlay(v, 8, 8, 16, 16, dot, 10) == BV_E_INVALID, "short overlay accepted");
    struct rusage r0, r1;
    getrusage(RUSAGE_SELF, &r0);
    uint64_t t0 = bvm_now_ns();
    size_t bytes = 0;
    int shown = 0;
    for (int i = 0; i < n; i++) @autoreleasepool {
        uint64_t due = t0 + (uint64_t)i * 16666667, now = bvm_now_ns();
        if (due > now) usleep((useconds_t)((due - now) / 1000));
        bv_frame f = {0};
        uint64_t a = bvm_now_ns();
        NSData *data = [enc encode:src[i % 30] info:&f];
        uint64_t b = bvm_now_ns();
        int32_t s = bv_view_submit(v, &f, data.bytes, data.length);
        CHECK(!s, "submit %d gave %d", i, s);
        bytes += data.length;
        bv_view_stats st = {0};
        for (int k = 0; k < 60 && st.last_id != f.id; k++) usleep(250), bv_view_get_stats(v, &st);
        e[i] = (b - a) / 1e6, d[i] = st.decode_ns / 1e6;
        if (st.last_id == f.id) p[shown++] = st.present_ns / 1e6;
    }
    getrusage(RUSAGE_SELF, &r1);
    double secs = (bvm_now_ns() - t0) / 1e9;
    double cpu = (r1.ru_utime.tv_sec - r0.ru_utime.tv_sec) + (r1.ru_stime.tv_sec - r0.ru_stime.tv_sec) + (r1.ru_utime.tv_usec - r0.ru_utime.tv_usec + r1.ru_stime.tv_usec - r0.ru_stime.tv_usec) / 1e6;
    bv_view_stats st = {0};
    bv_view_get_stats(v, &st);
    printf("%s %dx%d hidden view, %d frames at 60 fps, hardware decode %s, %.1f Mb/s, process CPU %.1f%% of a core, peak memory %ld MB\n",
           codec == BV_CODEC_HEVC ? "hevc" : "h264", w, h, n, st.hardware ? "yes" : "no", bytes * 8 / secs / 1e6, 100 * cpu / secs, r1.ru_maxrss >> 20);
    line("encode", e, n);
    line("decode", d, n);
    if (shown) line("submit to GPU finished", p, shown);
    CHECK(shown > n * 9 / 10, "only %d of %d frames were drawn", shown, n);
    CHECK(!bv_view_close(v), "close");
    CHECK(bv_view_submit(v, &(bv_frame){0}, dot, 4) == BV_E_GONE, "closed view still accepted frames");
    for (int i = 0; i < 30; i++) CVPixelBufferRelease(src[i]);
    free(e), free(d), free(p);
}

int main(void) {
    @autoreleasepool {
        CHECK(sizeof(bv_frame) == 48 && sizeof(bv_input) == 24 && sizeof(bv_stream_config) == 48 && sizeof(bv_cursor) == 40 &&
              sizeof(bv_view_config) == 32 && sizeof(bv_event) == 40 && sizeof(bv_view_stats) == 48, "struct sizes differ from the header");
        int keys = 0;
        for (uint32_t u = 4; u < 232; u++) {
            uint16_t k = bvm_hid_to_mac(u);
            if (k == 0xFFFF) continue;
            keys++;
            CHECK(bvm_hid_to_mac(bvm_mac_to_hid(k)) == k, "key %u doesn't map back", u);
        }
        printf("%d keys map both ways; decodes mask %d\n", keys, bv_view_codecs());
        av1_test();
        codec_test(BV_CODEC_HEVC, 1280, 720);
        codec_test(BV_CODEC_H264, 1280, 720);
        uint32_t both[] = {BV_CODEC_HEVC, BV_CODEC_H264};
        for (int i = 0; i < 2; i++) size_test(both[i], 1920, 1080), size_test(both[i], 1366, 768), size_test(both[i], 3840, 2160);
        if (getenv("CODEC_ONLY")) return g_bad != 0;
        view_test(BV_CODEC_HEVC, 2560, 1440, 300);
        view_test(BV_CODEC_HEVC, 3840, 2160, 300);
        view_test(BV_CODEC_H264, 1920, 1080, 300);
        printf(g_bad ? "%d FAILED\n" : "all passed\n", g_bad);
        return g_bad != 0;
    }
}

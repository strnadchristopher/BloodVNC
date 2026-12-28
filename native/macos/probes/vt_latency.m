// VideoToolbox round-trip latency probe on synthetic desktop-like frames.
// No screen capture and no permissions needed.
//   clang -O2 -fobjc-arc vt_latency.m -o vt_latency -framework Foundation -framework VideoToolbox \
//     -framework CoreMedia -framework CoreVideo -framework Metal -framework IOSurface
//   ./vt_latency hevc|h264 WIDTH HEIGHT FPS FRAMES MBPS
// Environment: NV12=1 feeds the encoder 4:2:0 (converted before timing), LL=0 turns off low-latency rate
// control, SPEED=0 leaves speed-over-quality unset, DECNV12=1 decodes to 4:2:0 instead of BGRA.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <VideoToolbox/VideoToolbox.h>
#include <mach/mach_time.h>
#include <math.h>
#include <sys/resource.h>

#define MAXF 2000
static double g_enc_in[MAXF], g_enc_out[MAXF], g_dec_in[MAXF], g_dec_out[MAXF];
static size_t g_bytes[MAXF];
static int g_dropped, g_dec_fail, g_tex_ok, g_frames;
static VTDecompressionSessionRef g_dec;
static CVMetalTextureCacheRef g_cache;
static CVPixelBufferRef g_src[MAXF];
static double g_psnr_sum;
static int g_psnr_n;
static dispatch_semaphore_t g_done;

static double now_ms(void) {
    static mach_timebase_info_data_t tb;
    if (!tb.denom) mach_timebase_info(&tb);
    return (double)mach_absolute_time() * tb.numer / tb.denom / 1e6;
}

static uint32_t hash32(uint32_t x) { x ^= x >> 16; x *= 0x7feb352du; x ^= x >> 15; x *= 0x846ca68bu; return x ^ (x >> 16); }

// Window-like panels with glyph-sized high-contrast marks, scrolling 3 px per frame.
static void draw(CVPixelBufferRef pb, int f) {
    CVPixelBufferLockBaseAddress(pb, 0);
    uint8_t *base = CVPixelBufferGetBaseAddress(pb);
    size_t rb = CVPixelBufferGetBytesPerRow(pb), w = CVPixelBufferGetWidth(pb), h = CVPixelBufferGetHeight(pb);
    for (size_t y = 0; y < h; y++) {
        uint32_t *row = (uint32_t *)(base + y * rb);
        size_t sy = y + (size_t)f * 3;
        for (size_t x = 0; x < w; x++) {
            bool side = x < w / 5;
            size_t yy = side ? y : sy;
            uint32_t px = side ? 0xFF20242Cu : 0xFF14161Au;
            if (yy % 24 < 14 && x % 12 < 9) {
                uint32_t g = hash32((uint32_t)(yy / 24 * 4099 + x / 12));
                if ((g & 7) > 1 && (hash32(g + (uint32_t)((yy % 24) / 2 * 5 + (x % 12) / 2)) & 1)) px = side ? 0xFF9AA4B2u : 0xFFE6E8ECu;
            }
            row[x] = px;
        }
    }
    CVPixelBufferUnlockBaseAddress(pb, 0);
}

static bool flag(const char *k, bool dflt) { const char *v = getenv(k); return v ? atoi(v) != 0 : dflt; }

static void psnr(CVPixelBufferRef a, CVPixelBufferRef b) {
    if (CVPixelBufferGetPixelFormatType(a) != kCVPixelFormatType_32BGRA || CVPixelBufferGetPixelFormatType(b) != kCVPixelFormatType_32BGRA) return;
    CVPixelBufferLockBaseAddress(a, 1);
    CVPixelBufferLockBaseAddress(b, 1);
    size_t w = CVPixelBufferGetWidth(a), h = CVPixelBufferGetHeight(a);
    double se = 0;
    for (size_t y = 0; y < h; y += 2) {
        const uint8_t *p = (uint8_t *)CVPixelBufferGetBaseAddress(a) + y * CVPixelBufferGetBytesPerRow(a);
        const uint8_t *q = (uint8_t *)CVPixelBufferGetBaseAddress(b) + y * CVPixelBufferGetBytesPerRow(b);
        for (size_t x = 0; x < w * 4; x++) { if ((x & 3) == 3) continue; double d = (double)p[x] - q[x]; se += d * d; }
    }
    CVPixelBufferUnlockBaseAddress(b, 1);
    CVPixelBufferUnlockBaseAddress(a, 1);
    double mse = se / ((double)w * 3 * ((h + 1) / 2));
    g_psnr_sum += mse > 0 ? 10 * log10(255 * 255 / mse) : 99;
    g_psnr_n++;
}

static void on_decoded(void *ctx, void *ref, OSStatus st, VTDecodeInfoFlags fl, CVImageBufferRef img, CMTime pts, CMTime dur) {
    int i = (int)(intptr_t)ref;
    if (st || !img) { g_dec_fail++; dispatch_semaphore_signal(g_done); return; }
    CVMetalTextureRef t = NULL;
    bool planar = CVPixelBufferIsPlanar(img);
    CVMetalTextureCacheCreateTextureFromImage(NULL, g_cache, img, NULL, planar ? MTLPixelFormatR8Unorm : MTLPixelFormatBGRA8Unorm,
        CVPixelBufferGetWidth(img), CVPixelBufferGetHeight(img), 0, &t);
    if (t && CVMetalTextureGetTexture(t) && CVPixelBufferGetIOSurface(img)) g_tex_ok++;
    g_dec_out[i] = now_ms();
    if (t) CFRelease(t);
    if (i % 60 == 59) psnr(g_src[i], img);
    dispatch_semaphore_signal(g_done);
}

static void on_encoded(void *ctx, void *ref, OSStatus st, VTEncodeInfoFlags fl, CMSampleBufferRef sb) {
    int i = (int)(intptr_t)ref;
    g_enc_out[i] = now_ms();
    if (st || !sb || (fl & kVTEncodeInfo_FrameDropped)) { g_dropped++; dispatch_semaphore_signal(g_done); return; }
    g_bytes[i] = CMSampleBufferGetTotalSampleSize(sb);
    if (!g_dec) {
        NSDictionary *spec = @{(id)kVTVideoDecoderSpecification_RequireHardwareAcceleratedVideoDecoder: @YES};
        NSDictionary *attrs = @{(id)kCVPixelBufferPixelFormatTypeKey: @(flag("DECNV12", false) ? kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange : kCVPixelFormatType_32BGRA),
                                (id)kCVPixelBufferMetalCompatibilityKey: @YES, (id)kCVPixelBufferIOSurfacePropertiesKey: @{}};
        VTDecompressionOutputCallbackRecord cb = {on_decoded, NULL};
        OSStatus e = VTDecompressionSessionCreate(NULL, CMSampleBufferGetFormatDescription(sb), (__bridge CFDictionaryRef)spec,
                                                  (__bridge CFDictionaryRef)attrs, &cb, &g_dec);
        if (e) { printf("decoder create failed %d\n", (int)e); exit(1); }
        VTSessionSetProperty(g_dec, kVTDecompressionPropertyKey_RealTime, kCFBooleanTrue);
    }
    g_dec_in[i] = now_ms();
    OSStatus e = VTDecompressionSessionDecodeFrame(g_dec, sb, kVTDecodeFrame_EnableAsynchronousDecompression | kVTDecodeFrame_1xRealTimePlayback,
                                                   (void *)(intptr_t)i, NULL);
    if (e) { g_dec_fail++; dispatch_semaphore_signal(g_done); }
}

static int cmp(const void *a, const void *b) { double d = *(double *)a - *(double *)b; return d < 0 ? -1 : d > 0; }
static void stats(const char *name, double *a, double *b) {
    static double v[MAXF];
    int n = 0;
    for (int i = 10; i < g_frames; i++) if (a[i] > 0 && b[i] > 0) v[n++] = b[i] - a[i];
    if (!n) { printf("  %-22s no samples\n", name); return; }
    qsort(v, n, sizeof *v, cmp);
    printf("  %-22s p50 %6.2f  p95 %6.2f  p99 %6.2f  max %6.2f ms (n=%d)\n", name, v[n / 2], v[n * 95 / 100], v[n * 99 / 100], v[n - 1], n);
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc < 7) { puts("usage: vt_latency hevc|h264 W H FPS FRAMES MBPS"); return 2; }
        bool hevc = !strcmp(argv[1], "hevc");
        int w = atoi(argv[2]), h = atoi(argv[3]), fps = atoi(argv[4]);
        g_frames = MIN(atoi(argv[5]), MAXF);
        double mbps = atof(argv[6]);
        g_done = dispatch_semaphore_create(0);
        CVMetalTextureCacheCreate(NULL, NULL, MTLCreateSystemDefaultDevice(), NULL, &g_cache);

        NSDictionary *spec = @{(id)kVTVideoEncoderSpecification_EnableLowLatencyRateControl: @(flag("LL", true)),
                               (id)kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder: @YES};
        VTCompressionSessionRef enc = NULL;
        OSStatus e = VTCompressionSessionCreate(NULL, w, h, hevc ? kCMVideoCodecType_HEVC : kCMVideoCodecType_H264,
                                                (__bridge CFDictionaryRef)spec, NULL, NULL, on_encoded, NULL, &enc);
        if (e) { printf("%s %dx%d low-latency hardware encoder: create failed %d\n", argv[1], w, h, (int)e); return 1; }
        #define SET(k, v) do { OSStatus s = VTSessionSetProperty(enc, k, v); if (s) printf("  note: %s -> %d\n", #k, (int)s); } while (0)
        SET(kVTCompressionPropertyKey_RealTime, kCFBooleanTrue);
        SET(kVTCompressionPropertyKey_AllowFrameReordering, kCFBooleanFalse);
        if (flag("SPEED", true)) SET(kVTCompressionPropertyKey_PrioritizeEncodingSpeedOverQuality, kCFBooleanTrue);
        SET(kVTCompressionPropertyKey_AverageBitRate, (__bridge CFTypeRef)@((long)(mbps * 1e6)));
        SET(kVTCompressionPropertyKey_ExpectedFrameRate, (__bridge CFTypeRef)@(fps));
        SET(kVTCompressionPropertyKey_MaxKeyFrameInterval, (__bridge CFTypeRef)@(100000));
        SET(kVTCompressionPropertyKey_ProfileLevel, hevc ? kVTProfileLevel_HEVC_Main_AutoLevel : kVTProfileLevel_H264_High_AutoLevel);
        VTCompressionSessionPrepareToEncodeFrames(enc);

        // Pre-render so drawing cost is outside the measurement. A 60-frame ring keeps memory bounded.
        enum { RING = 60 };
        CVPixelBufferRef ring[RING];
        NSDictionary *pa = @{(id)kCVPixelBufferIOSurfacePropertiesKey: @{}, (id)kCVPixelBufferMetalCompatibilityKey: @YES};
        for (int i = 0; i < RING; i++) {
            if (CVPixelBufferCreate(NULL, w, h, kCVPixelFormatType_32BGRA, (__bridge CFDictionaryRef)pa, &ring[i])) return 1;
            draw(ring[i], i);
        }
        if (flag("NV12", false)) {
            VTPixelTransferSessionRef x = NULL;
            VTPixelTransferSessionCreate(NULL, &x);
            for (int i = 0; i < RING; i++) {
                CVPixelBufferRef y = NULL;
                if (CVPixelBufferCreate(NULL, w, h, kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange, (__bridge CFDictionaryRef)pa, &y)) return 1;
                if (VTPixelTransferSessionTransferImage(x, ring[i], y)) return 1;
                CVPixelBufferRelease(ring[i]);
                ring[i] = y;
            }
        }
        struct rusage r0, r1;
        getrusage(RUSAGE_SELF, &r0);
        double t0 = now_ms();
        for (int i = 0; i < g_frames; i++) {
            double due = t0 + i * 1000.0 / fps, wait = due - now_ms();
            if (wait > 0) usleep((useconds_t)(wait * 1000));
            g_src[i] = ring[i % RING];
            g_enc_in[i] = now_ms();
            OSStatus s = VTCompressionSessionEncodeFrame(enc, g_src[i], CMTimeMake(i, fps), CMTimeMake(1, fps), NULL, (void *)(intptr_t)i, NULL);
            if (s) { printf("  encode error %d\n", (int)s); return 1; }
        }
        VTCompressionSessionCompleteFrames(enc, kCMTimeInvalid);
        if (g_dec) VTDecompressionSessionWaitForAsynchronousFrames(g_dec);
        int got = 0;
        while (got < g_frames && !dispatch_semaphore_wait(g_done, dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC))) got++;
        double t1 = now_ms();
        getrusage(RUSAGE_SELF, &r1);
        double cpu = (r1.ru_utime.tv_sec - r0.ru_utime.tv_sec + r1.ru_stime.tv_sec - r0.ru_stime.tv_sec) * 1e3 +
                     (r1.ru_utime.tv_usec - r0.ru_utime.tv_usec + r1.ru_stime.tv_usec - r0.ru_stime.tv_usec) / 1e3;
        size_t total = 0;
        for (int i = 0; i < g_frames; i++) total += g_bytes[i];
        CFBooleanRef hw = NULL;
        VTSessionCopyProperty(enc, kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder, NULL, &hw);
        printf("%s%s%s%s %dx%d @%d target %.0f Mb/s, hardware encoder: %s\n", argv[1], flag("NV12", false) ? " nv12-in" : "",
               flag("LL", true) ? " low-latency" : "", flag("DECNV12", false) ? " nv12-out" : "", w, h, fps, mbps, hw == kCFBooleanTrue ? "yes" : "unconfirmed");
        stats("encode", g_enc_in, g_enc_out);
        stats("decode to texture", g_dec_in, g_dec_out);
        stats("encode start to texture", g_enc_in, g_dec_out);
        printf("  actual %.1f Mb/s, first frame %zu KB, dropped %d, decode failures %d, zero-copy textures %d/%d\n",
               total * 8 / ((t1 - t0) / 1e3) / 1e6, g_bytes[0] / 1024, g_dropped, g_dec_fail, g_tex_ok, g_frames);
        printf("  RGB PSNR %.1f dB over %d sampled frames, process CPU %.1f%% of one core (includes PSNR maths)\n",
               g_psnr_n ? g_psnr_sum / g_psnr_n : 0, g_psnr_n, 100 * cpu / (t1 - t0));
    }
    return 0;
}

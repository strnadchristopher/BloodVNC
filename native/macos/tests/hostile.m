// Hostile video through the Mac viewer's decoder. Command line only: no window, no input, no network.
//   hostile [-s] [-m SECONDS] [-w WIDTH -h HEIGHT] FILE...
// Each FILE: 1 byte codec (odd = HEVC), then [2 bytes little-endian length][packet] repeated.
//   -s  Apple's software decoder instead of the hardware one
//   -m  keep changing the files at random for this long; otherwise each is played once, unchanged
//   -o  with SEED and -m: write the first changed input to this file and stop, to keep one that went wrong
//   -w -h  the size in the frame header; without them the test uses the coded size each stream claims
// Prints the file and seed before each input when HOSTILE_LOG is set, so the last line names the culprit after a crash.
#import <VideoToolbox/VideoToolbox.h>
static bool software;
#define VTDecompressionSessionCreate(a, f, spec, ...) VTDecompressionSessionCreate(a, f, software ? \
    (__bridge CFDictionaryRef)@{(id)kVTVideoDecoderSpecification_EnableHardwareAcceleratedVideoDecoder: @NO} : spec, __VA_ARGS__)
#import "../bv_codec.m"
#include <mach/mach.h>

static uint64_t rng;
static uint32_t rnd(uint32_t n) { rng ^= rng << 13, rng ^= rng >> 7, rng ^= rng << 17; return n ? (uint32_t)(rng >> 16) % n : 0; }
static double footprint(void) {
    task_vm_info_data_t t;
    mach_msg_type_number_t n = TASK_VM_INFO_COUNT;
    task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&t, &n);
    return t.phys_footprint / 1048576.0;
}
static uint64_t shown, refused, damaged, packets, hw, slowest;

static void play(NSData *in, uint32_t w, uint32_t h) {
    const uint8_t *p = in.bytes;
    size_t n = in.length, at = 1;
    if (n < 4) return;
    BVDecoder *d = [BVDecoder new];
    bool hevc = p[0] & 1;
    uint32_t cw = w, ch = h;
    for (uint64_t id = 1; at + 2 < n && id < 40; id++) @autoreleasepool {
        size_t len = MIN(p[at] | (size_t)p[at + 1] << 8, n - at - 2);
        uint8_t *q = malloc(len ?: 1);  // its own block, so reading past the end is caught
        memcpy(q, p + at + 2, len);
        at += 2 + len;
        nal u[512];
        size_t c = split(q, len, u, 512);
        bool key = false;
        for (size_t i = 0; i < c; i++) {
            if (!u[i].n) continue;
            int t = hevc ? u[i].p[0] >> 1 & 63 : u[i].p[0] & 31;
            uint64_t a, b;
            if (t != (hevc ? 33 : 7)) continue;
            key = true;
            if (!w && coded_size(u[i].p, u[i].n, hevc, &a, &b)) cw = (uint32_t)a, ch = (uint32_t)b;
        }
        bv_frame f = {.id = id, .width = cw, .height = ch, .codec = hevc ? BV_CODEC_HEVC : BV_CODEC_H264, .flags = key ? BV_FRAME_KEY : 0,
                      .ref_id_lo = 0};
        int32_t st = 0;
        uint64_t t0 = bvm_now_ns();
        CVPixelBufferRef pb = [d decode:q length:len info:&f status:&st];
        slowest = MAX(slowest, bvm_now_ns() - t0);
        packets++;
        if (pb) {
            CVPixelBufferLockBaseAddress(pb, 1);
            volatile uint32_t sum = 0;
            for (size_t i = 0; i < CVPixelBufferGetPlaneCount(pb); i++) {
                const uint8_t *y = CVPixelBufferGetBaseAddressOfPlane(pb, i);
                size_t r = CVPixelBufferGetBytesPerRowOfPlane(pb, i);
                for (size_t j = 0; j < CVPixelBufferGetHeightOfPlane(pb, i); j++) sum += y[j * r] + y[j * r + CVPixelBufferGetWidthOfPlane(pb, i) - 1];
            }
            CVPixelBufferUnlockBaseAddress(pb, 1);
            CVPixelBufferRelease(pb);
            shown++, hw += d.hardware;
        } else if (st == BV_E_INVALID) refused++;
        else damaged++;
        free(q);
    }
    [d invalidate];
}

int main(int argc, char **argv) {
    int o, secs = 0;
    const char *save = NULL;
    uint32_t w = 0, h = 0;
    while ((o = getopt(argc, argv, "sm:w:h:o:")) != -1)
        if (o == 's') software = true;
        else if (o == 'o') save = optarg;
        else if (o == 'm') secs = atoi(optarg);
        else if (o == 'w') w = (uint32_t)atoi(optarg);
        else if (o == 'h') h = (uint32_t)atoi(optarg);
        else return 2;
    NSMutableArray<NSData *> *in = [NSMutableArray new];
    for (int i = optind; i < argc; i++) { NSData *d = [NSData dataWithContentsOfFile:@(argv[i])]; if (d) [in addObject:d]; }
    if (!in.count) return 2;
    uint64_t t0 = bvm_now_ns(), runs = 0, seed = getenv("SEED") ? strtoull(getenv("SEED"), NULL, 10) : t0;
    double top = 0;
    bool log = getenv("HOSTILE_LOG");
    if (!secs) for (NSData *d in in) @autoreleasepool { play(d, w, h); runs++; top = MAX(top, footprint()); }
    for (; secs && bvm_now_ns() - t0 < (uint64_t)secs * 1000000000; runs++) @autoreleasepool {
        rng = (seed + runs) * 0x9E3779B97F4A7C15ull | 1;
        uint32_t which = rnd((uint32_t)in.count);
        NSMutableData *m = [in[which] mutableCopy];
        uint8_t *b = m.mutableBytes;
        uint32_t n = (uint32_t)m.length;
        if (log) fprintf(stderr, "file %s SEED=%llu\n", argv[optind + (int)which], seed + runs);
        for (uint32_t k = 1 + rnd(8); k && n > 4; k--) {
            uint32_t at = rnd(3) ? rnd(n) : rnd(MIN(n, 120));  // headers are near the start
            switch (rnd(4)) {
                case 0: b[at] ^= 1 << rnd(8); break;
                case 1: b[at] = (uint8_t)rnd(256); break;
                case 2: b[at] = rnd(2) ? 0xFF : 0; break;
                default: { uint32_t c = MIN(1 + rnd(32), n - at), from = rnd(n - c + 1); memmove(b + at, b + from, c); }
            }
        }
        if (save) return ![m writeToFile:@(save) atomically:NO];
        play(m, w, h);
        top = MAX(top, footprint());
    }
    printf("%llu inputs, %llu packets: %llu shown (%llu by hardware), %llu refused, %llu damaged, %d stuck; slowest %.0f ms, memory peak %.0f MB, first seed %llu\n",
           runs, packets, shown, hw, refused, damaged, g_stuck, slowest / 1e6, top, seed);
    return 0;
}

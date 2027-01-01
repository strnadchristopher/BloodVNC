/* AV1 on a real GPU decoder, with streams made on the CPU, since few GPUs can make them. For tests only: it needs an
 * FFmpeg with libaom, which releases don't have.
 *   cc -std=gnu11 -DBVC_TEST_AV1 av1_test.c bv_codec.c $(pkg-config --cflags --libs libavcodec libavutil libswscale libva libva-drm libdrm) -lm
 *   ./a.out [W H]
 * -DBVC_TEST_DAMAGE adds damaged pictures. They could hang the GPU, so never on one that draws somebody's desktop unless
 * its owner agreed. */
#include "bv_codec.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
extern int bvc_test_soft, bvc_test_break;
static int failed;
static void ok(const char *name, int good) { printf("%s  %s\n", good ? "ok  " : "FAIL", name); if (!good) failed = 1; fflush(stdout); }
static void draw(uint32_t *p, int W, int H, int t) {
    for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) p[y * W + x] = ((x / 8 * 37 ^ y / 16 * 91) & 63) < 20 ? 0xcdd6f4 : 0x1e1e2e;
    for (int y = 40; y < 140 && y < H; y++) for (int x = 0; x < 100; x++) p[y * W + (x + t * 6) % W] = 0xf38ba8;
}
/* Is the picture the one that was drawn? Mean error of luma, sampled. */
static double off(bvc_decoder *d, const uint32_t *px, int W, int H) {
    bvc_frame f; double e = 0; long n = 0;
    if (bvc_dec_download(d, &f) || f.width != W || f.height != H) return 999;
    for (int y = 0; y < H; y += 3) for (int x = 0; x < W; x += 3, n++) {
        uint32_t v = px[y * W + x];
        double Y = 16 + 219.0 / 255 * (0.2126 * (v >> 16 & 255) + 0.7152 * (v >> 8 & 255) + 0.0722 * (v & 255));
        e += abs((int)Y - f.plane[0][y * f.stride[0] + x]);
    }
    return e / n;
}
static bvc_encoder *enc(int W, int H, uint32_t codecs, int kbps) {
    char err[200] = ""; bvc_encoder *e = bvc_enc_best(&(bvc_enc_config){ .width = W, .height = H, .fps = 60, .kbps = kbps }, codecs, err, sizeof err);
    if (!e) printf("no encoder: %s\n", err);
    return e;
}

int main(int c, char **v) {
    int W = c > 2 ? atoi(v[1]) : 1920, H = c > 2 ? atoi(v[2]) : 1080, good; char err[200] = "";
    uint32_t *px = calloc((size_t)3840 * 2160, 4); bvc_packet p; bvc_frame f; bvc_encoder *e; bvc_decoder *d;

    /* A GPU that can't encode AV1. */
    bvc_test_soft = 0;
    for (int b = BVC_VAAPI; b <= BVC_NVENC; b++) {
        e = bvc_enc_open(&(bvc_enc_config){ .codec = BVC_AV1, .backend = b, .width = W, .height = H, .fps = 60 }, err, sizeof err);
        printf("      %s: %s\n", b == BVC_VAAPI ? "av1_vaapi" : "av1_nvenc", e ? "opens on this GPU" : err); bvc_enc_close(e);
    }
    e = enc(W, H, 7, 0); printf("      best for a viewer with everything: %s\n", e ? bvc_enc_name(e) : "none"); ok("there is an encoder either way", !!e); bvc_enc_close(e);
    e = enc(W, H, 1, 0); ok("a viewer with only H.264 gets H.264", e && strstr(bvc_enc_name(e), "264")); bvc_enc_close(e);
    ok("a viewer with only AV1 and a GPU without it gets nothing, or real AV1", !(e = enc(W, H, 4, 0)) || strstr(bvc_enc_name(e), "av1")); bvc_enc_close(e);
    bvc_test_soft = 1;
    e = enc(W, H, 3, 0); ok("a viewer without AV1 never gets it", e && !strstr(bvc_enc_name(e), "av1")); bvc_enc_close(e);

    if (!bvc_dec_av1(NULL)) { printf("this GPU doesn't decode AV1; the rest needs it\n"); return failed; }
    ok("the probe picture decodes on the GPU", 1);

    /* Each picture comes back at once, on the GPU, and is the right one. */
    e = enc(W, H, 7, 0); d = bvc_dec_open(BVC_AV1, BVC_AUTO, NULL, err, sizeof err);
    if (!e || !d) { ok("open", 0); return 1; }
    good = 0; double worst = 0;
    for (int t = 0; t < 90; t++) {
        draw(px, W, H, t); bvc_dec_expect(d, W, H);
        if (bvc_enc_pixels(e, (uint8_t *)px, W * 4, W, H, NULL, 0, t, t == 45, &p) || p.codec != 4 || p.key != (t == 0 || t == 45)) break;
        if (bvc_dec_packet(d, p.data, p.size, t, &f) != 1 || f.pts != t || !bvc_dec_is_hw(d)) break;
        if (t % 10 == 9) { double o = off(d, px, W, H); if (o > worst) worst = o; }
        good++;
    }
    printf("      %d of 90 pictures, mean luma error at most %.2f\n", good, worst); ok("one picture in, the same one out", good == 90 && worst < 6);

    /* A lost picture, then a key frame. */
    bvc_enc_pixels(e, (uint8_t *)px, W * 4, W, H, NULL, 0, 90, 0, &p); draw(px, W, H, 200);
    bvc_enc_pixels(e, (uint8_t *)px, W * 4, W, H, NULL, 0, 91, 1, &p);
    ok("a key frame repairs a loss", p.key && bvc_dec_packet(d, p.data, p.size, 91, &f) == 1 && off(d, px, W, H) < 6);

    /* Real streams of the wrong size, on the same decoder, each followed by honest ones. */
    static const int lies[][2] = { { 3840, 2160 }, { 640, 360 }, { 1080, 1920 }, { 2048, 1080 } };
    for (int i = 0; i < 4; i++) {
        int w = lies[i][0], h = lies[i][1]; bvc_encoder *l = enc(w, h, 4, 0); draw(px, w, h, 0);
        int r = l && !bvc_enc_pixels(l, (uint8_t *)px, w * 4, w, h, NULL, 0, 0, 1, &p) ? bvc_dec_packet(d, p.data, p.size, 100, &f) : 9;
        char name[80]; snprintf(name, sizeof name, "a %dx%d stream announced as %dx%d is refused", w, h, W, H); ok(name, r == -1);
        bvc_enc_close(l); draw(px, W, H, i);
        bvc_enc_pixels(e, (uint8_t *)px, W * 4, W, H, NULL, 0, 101, 0, &p); int still = bvc_dec_packet(d, p.data, p.size, 101, &f);
        bvc_enc_pixels(e, (uint8_t *)px, W * 4, W, H, NULL, 0, 102, 1, &p); int key = bvc_dec_packet(d, p.data, p.size, 102, &f) == 1 && off(d, px, W, H) < 6;
        draw(px, W, H, i + 1); bvc_enc_pixels(e, (uint8_t *)px, W * 4, W, H, NULL, 0, 103, 0, &p);
        ok("only a key frame gets in after it, and honest pictures show again", still == -1 && key && bvc_dec_packet(d, p.data, p.size, 103, &f) == 1 && off(d, px, W, H) < 6);
    }
#ifndef BVC_TEST_DAMAGE
    printf("      damaged pictures: left out of this build\n");
#else
    /* Damage anywhere must not crash, hang or change the size. */
    unsigned r = 7; int wrong = 0, refused = 0; uint8_t *bad = malloc(8 << 20);
    for (int i = 0; i < 300; i++) {
        draw(px, W, H, i); bvc_enc_pixels(e, (uint8_t *)px, W * 4, W, H, NULL, 0, i, i % 3 == 0, &p); size_t n = p.size;
        memcpy(bad, p.data, n); for (int k = 0; k < 4; k++) { r = r * 1103515245u + 12345; bad[k < 2 ? (r >> 8) % 32 % n : (r >> 8) % n] ^= (uint8_t)(1 << (r >> 4 & 7)); }
        if (i % 7 == 0) n = 1 + (r >> 9) % n;
        int q = bvc_dec_packet(d, bad, n, i, &f); if (q < 0) refused++; if (q == 1 && (f.width != W || f.height != H)) wrong++;
    }
    printf("      %d of 300 damaged pictures refused\n", refused); ok("damage never changes the size", !wrong);
    draw(px, W, H, 5); bvc_enc_pixels(e, (uint8_t *)px, W * 4, W, H, NULL, 0, 999, 1, &p);
    int back = bvc_dec_packet(d, p.data, p.size, 999, &f); double o = back == 1 ? off(d, px, W, H) : 999;
    printf("      after damage: %d, error %.2f\n", back, o); ok("an honest key frame decodes after all that", back == 1 && o < 6);
#endif
    bvc_enc_close(e); bvc_dec_close(d);

    /* AV1 breaks in the middle: the very same picture goes out in the next format. */
    {
        e = enc(W, H, 7, 8000); d = bvc_dec_open(BVC_AV1, BVC_AUTO, NULL, err, sizeof err); uint32_t now = 4; int seen = 0, keyed = 0; bvc_test_break = 20;
        for (int t = 0; t < 40 && e; t++) {
            draw(px, W, H, t); if (bvc_enc_pixels(e, (uint8_t *)px, W * 4, W, H, NULL, 0, t, 0, &p)) break;
            if (p.codec != now) { keyed = p.key && t == 19; now = p.codec; bvc_dec_close(d); d = bvc_dec_open(now == 2 ? BVC_HEVC : BVC_H264, BVC_AUTO, NULL, err, sizeof err); }
            bvc_dec_expect(d, W, H); if (bvc_dec_packet(d, p.data, p.size, t, &f) == 1 && f.pts == t) seen++;
        }
        printf("      then %s, %d of 40 pictures shown\n", e ? bvc_enc_name(e) : "nothing", seen);
        ok("AV1 stops, HEVC or H.264 starts with a key frame, nothing is lost", seen == 40 && keyed && now != 4); bvc_enc_close(e); bvc_dec_close(d);
    }
    e = enc(W, H, 7, 0); ok("the next stream doesn't start with AV1", e && !strstr(bvc_enc_name(e), "av1")); bvc_enc_close(e);
    printf(failed ? "FAILED\n" : "all passed\n"); return failed;
}

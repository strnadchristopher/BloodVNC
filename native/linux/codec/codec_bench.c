/* Encodes a synthetic desktop (text-like detail, a moving window), decodes it, checks the picture
 * and prints latency. usage: codec_bench W H FRAMES KBPS QUALITY */
#include "bv_codec.h"
#include <fcntl.h>
#include <gbm.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; }
static double cpu(void) { struct rusage u; getrusage(RUSAGE_SELF, &u); return (u.ru_utime.tv_sec + u.ru_stime.tv_sec) * 1e3 + (u.ru_utime.tv_usec + u.ru_stime.tv_usec) / 1e3; }
static int cmp(const void *a, const void *b) { double d = *(double *)a - *(double *)b; return (d > 0) - (d < 0); }

static void draw(uint32_t *p, int s, int W, int H, int t) {
    for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) {
        uint32_t c = 0x1e1e2e;
        unsigned g = (unsigned)(x / 8) * 2654435761u ^ (unsigned)(y / 18) * 40503u;
        if (y % 18 < 12 && ((g >> ((x % 8) + (y % 18) % 5)) & 1) && (x / 8) % 9) c = (g & 0x700) ? 0xcdd6f4 : 0x89b4fa;
        p[y * s + x] = c;
    }
    int wx = (t * 12) % (W - 400), wy = 100 + (t * 5) % (H - 400);
    for (int y = wy; y < wy + 300; y++) for (int x = wx; x < wx + 400; x++) p[y * s + x] = (y - wy < 24) ? 0xf38ba8 : 0xeff1f5 - ((x - wx) / 4) * 0x010101;
}

int main(int argc, char **argv) {
    int W = argc > 1 ? atoi(argv[1]) : 1920, H = argc > 2 ? atoi(argv[2]) : 1080, N = argc > 3 ? atoi(argv[3]) : 120;
    int kbps = argc > 4 ? atoi(argv[4]) : 0, q = argc > 5 ? atoi(argv[5]) : 0, bad = 0;
    struct { const char *n; int codec, be, dma; } T[] = {
        { "h264 vaapi dmabuf", 0, BVC_VAAPI, 1 }, { "hevc vaapi dmabuf", 1, BVC_VAAPI, 1 },
        { "h264 vaapi pixels", 0, BVC_VAAPI, 0 }, { "hevc vaapi pixels", 1, BVC_VAAPI, 0 }, { "h264 software", 0, BVC_SOFTWARE, 0 },
        { "av1 vaapi dmabuf", 2, BVC_VAAPI, 1 }, { "av1 nvenc pixels", 2, BVC_NVENC, 0 }, { "av1 cpu, for tests", 2, BVC_SOFTWARE, 0 } };
    int gfd = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
    struct gbm_device *g = gfd >= 0 ? gbm_create_device(gfd) : NULL;
    for (unsigned i = 0; i < sizeof T / sizeof *T; i++) {
        char err[200] = "";
        bvc_encoder *e = bvc_enc_open(&(bvc_enc_config){ .codec = T[i].codec, .backend = T[i].be, .width = W, .height = H, .fps = 60, .kbps = kbps, .quality = q }, err, sizeof err);
        if (!e) { printf("%-18s unavailable: %s\n", T[i].n, err); continue; }
        bvc_decoder *d = bvc_dec_open(T[i].codec, T[i].be == BVC_SOFTWARE ? BVC_SOFTWARE : BVC_AUTO, NULL, err, sizeof err);
        if (!d) { printf("%-18s no decoder: %s\n", T[i].n, err); bvc_enc_close(e); continue; }
        bvc_dec_expect(d, W, H);
        struct gbm_bo *bo = T[i].dma && g ? gbm_bo_create(g, W, H, GBM_FORMAT_XRGB8888, GBM_BO_USE_RENDERING) : NULL;
        uint32_t *px = malloc((size_t)W * H * 4);
        double *te = calloc(N, sizeof(double)), *td = calloc(N, sizeof(double)), se = 0, bytes = 0, c = 0; long cnt = 0; int shown = 0, hw = 0, keys = 0;
        for (int t = 0; t < N; t++) {
            draw(px, W, W, H, t);
            bvc_dmabuf b = { 0 };
            if (T[i].dma) {
                uint32_t st; void *h = NULL;
                char *m = bo ? gbm_bo_map(bo, 0, 0, W, H, GBM_BO_TRANSFER_WRITE, &st, &h) : NULL;
                if (!m) { printf("%-18s no test buffer\n", T[i].n); break; }
                for (int y = 0; y < H; y++) memcpy(m + (size_t)y * st, px + (size_t)y * W, W * 4);
                gbm_bo_unmap(bo, h);
                b = (bvc_dmabuf){ .width = W, .height = H, .planes = gbm_bo_get_plane_count(bo), .fourcc = GBM_FORMAT_XRGB8888, .modifier = gbm_bo_get_modifier(bo) };
                for (int k = 0; k < b.planes; k++) { b.fd[k] = k ? b.fd[0] : gbm_bo_get_fd(bo); b.offset[k] = gbm_bo_get_offset(bo, k); b.stride[k] = gbm_bo_get_stride_for_plane(bo, k); }
            }
            bvc_packet pk; bvc_frame f; double c0 = cpu(), a = now();
            int r = T[i].dma ? bvc_enc_dmabuf(e, &b, t, t == N / 2, &pk) : bvc_enc_pixels(e, (uint8_t *)px, W * 4, W, H, NULL, 0, t, t == N / 2, &pk);
            double m = now();
            if (T[i].dma) close(b.fd[0]);
            if (r) { printf("%-18s encode failed at %d\n", T[i].n, t); bad = 1; break; }
            bytes += pk.size; keys += pk.key;
            r = bvc_dec_packet(d, pk.data, pk.size, t, &f);
            double z = now(); c += cpu() - c0; te[t] = m - a; td[t] = z - m;
            if (r != 1 || f.pts != t) { printf("%-18s frame %d: decode %d pts %ld\n", T[i].n, t, r, r == 1 ? (long)f.pts : -1L); bad = 1; continue; }
            shown++; hw = f.hw;
            if (t % 30 == 29) {
                bvc_dec_download(d, &f);
                for (int y = 0; y < H; y += 2) for (int x = 0; x < W; x += 2) {
                    uint32_t v = px[y * W + x]; int R = v >> 16 & 255, G = v >> 8 & 255, B = v & 255;
                    double Y = 16 + 219.0 / 255 * (0.2126 * R + 0.7152 * G + 0.0722 * B), D = Y - f.plane[0][y * f.stride[0] + x]; se += D * D; cnt++;
                }
            }
        }
        qsort(te, N, sizeof *te, cmp); qsort(td, N, sizeof *td, cmp);
        printf("%-18s %-12s shown %d/%d keys %d dec-hw %d | enc ms p50 %.2f p99 %.2f | dec ms p50 %.2f p99 %.2f | luma PSNR %.1f dB | %.1f Mbit/s@60 | cpu %.2f ms/frame\n",
               T[i].n, bvc_enc_name(e), shown, N, keys, hw, te[N / 2], te[N * 99 / 100], td[N / 2], td[N * 99 / 100],
               cnt ? 10 * log10(219 * 219 / (se / cnt + 1e-9)) : 0, bytes * 8 * 60 / N / 1e6, c / N);
        fflush(stdout);
        if (bo) gbm_bo_destroy(bo);
        bvc_enc_close(e); bvc_dec_close(d); free(px); free(te); free(td);
    }
    return bad;
}

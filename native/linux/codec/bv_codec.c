#include "bv_codec.h"
#include "../../common/av1_size.h"
#include "../../common/av1_probe.h"
#include <stdatomic.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_drm.h>
#include <libavutil/hwcontext_vaapi.h>
#include <libavutil/opt.h>
#include <libswscale/swscale.h>
#include <va/va.h>
#include <va/va_drmcommon.h>
#include <va/va_vpp.h>

#define DEFAULT_NODE "/dev/dri/renderD128"
#define DEFAULT_QP 20

static void fail(char *err, size_t n, const char *fmt, ...) {
    if (!err || !n) return;
    va_list ap; va_start(ap, fmt); vsnprintf(err, n, fmt, ap); va_end(ap);
}

/* Present when linked into libbvnative.a, where libva is loaded at run time (dlstubs.sh). */
extern int bv_dl_va(void) __attribute__((weak));
extern int bv_dl_va_drm(void) __attribute__((weak));
extern int bv_dl_drm(void) __attribute__((weak));
static int have_va(void) {
    return !bv_dl_va || (bv_dl_va() && bv_dl_va_drm() && bv_dl_drm());
}

/* ---------------------------------------------------------------- encoder */

struct bvc_encoder {
    bvc_enc_config cfg;
    int backend, opened_key;      /* opened_key: the next frame must be a keyframe */
    int dead;                     /* AV1 failed, and nothing else opened on the same device */
    char *node;                   /* our copy of cfg.render_node */
    bv_av1 av1;
    AVCodecContext *ctx;
    AVPacket *pkt;
    AVFrame *frame;               /* last converted picture, kept for repeats */
    struct SwsContext *sws; int sws_w, sws_h;
    uint8_t *turned; size_t turned_len;
    AVBufferRef *dev, *pool;
    VADisplay va; VAConfigID vpp_cfg; VAContextID vpp;
    VASurfaceID rgb; VAImage img; int rgb_w, rgb_h;
};

static VADisplay va_of(AVBufferRef *dev) {
    return ((AVVAAPIDeviceContext *)((AVHWDeviceContext *)dev->data)->hwctx)->display;
}

/* AV1 counts quantisers from 0 to 255. This gives the one with the same step as H.264's and HEVC's 1..51. */
static int quant(int codec, int q) {
    static const uint8_t to[] = { 1, 1, 1, 1, 1, 2, 3, 4, 6, 7, 9, 11, 13, 16, 18, 22, 25, 29, 33, 38, 44, 50, 57, 65, 74, 84, 95 };
    if (codec != BVC_AV1) return q;
    return q < 27 ? to[q < 0 ? 0 : q] : q > 51 ? 255 : 95 + (q - 26) * 32 / 5;
}

/* BVC_TEST_AV1 (tests only, never in a release) makes AV1 on the CPU, for machines whose GPU can only decode it. */
#ifdef BVC_TEST_AV1
#define SOFT_AV1 "libaom-av1"
int bvc_test_soft = 1, bvc_test_break; /* use it at all; fail at this many pictures from now */
#else
#define SOFT_AV1 0
#endif

static int open_ctx(bvc_encoder *e, char *err, size_t n) {
    static const char *names[3][4] = {
        { 0, "libopenh264", "h264_vaapi", "h264_nvenc" }, { 0, 0, "hevc_vaapi", "hevc_nvenc" }, { 0, SOFT_AV1, "av1_vaapi", "av1_nvenc" } };
    const char *name = names[e->cfg.codec][e->backend];
#ifdef BVC_TEST_AV1
    if (e->cfg.codec == BVC_AV1 && !bvc_test_soft && e->backend == BVC_SOFTWARE) name = NULL;
#endif
    const AVCodec *c = name ? avcodec_find_encoder_by_name(name) : NULL;
    if (!c) { fail(err, n, "no such encoder in this build"); return -1; }
    AVCodecContext *x = avcodec_alloc_context3(c);
    if (!x) return -1;
    int fps = e->cfg.fps, q = quant(e->cfg.codec, e->cfg.quality ? e->cfg.quality : DEFAULT_QP);
    x->width = e->cfg.width; x->height = e->cfg.height;
    x->time_base = (AVRational){ 1, 1000000 };
    x->framerate = (AVRational){ fps, 1 };
    x->gop_size = 1 << 20;           /* keyframes only on request */
    x->max_b_frames = 0;
    x->flags |= AV_CODEC_FLAG_LOW_DELAY;
    x->colorspace = AVCOL_SPC_BT709; x->color_primaries = AVCOL_PRI_BT709;
    x->color_trc = AVCOL_TRC_BT709; x->color_range = AVCOL_RANGE_MPEG;
    if (e->cfg.kbps) {
        x->bit_rate = e->cfg.kbps * 1000LL;
        x->rc_max_rate = x->bit_rate;
        x->rc_buffer_size = (int)(x->bit_rate / fps * 4);   /* a scene change may take four frames' worth */
    }
    AVDictionary *o = NULL;
    if (e->backend == BVC_VAAPI) {
        x->pix_fmt = AV_PIX_FMT_VAAPI;
        x->hw_frames_ctx = av_buffer_ref(e->pool);
        av_dict_set(&o, "async_depth", "1", 0);
        av_dict_set(&o, "rc_mode", e->cfg.kbps ? "VBR" : "CQP", 0);
        if (!e->cfg.kbps) av_dict_set_int(&o, "qp", q, 0);
        else x->qmin = quant(e->cfg.codec, 10);
    } else if (e->backend == BVC_NVENC) {
        x->pix_fmt = AV_PIX_FMT_BGR0;
        av_dict_set(&o, "preset", "p3", 0); av_dict_set(&o, "tune", "ull", 0);
        av_dict_set(&o, "zerolatency", "1", 0); av_dict_set(&o, "delay", "0", 0);
        av_dict_set(&o, "forced-idr", "1", 0);
        av_dict_set(&o, "rc", e->cfg.kbps ? "cbr" : "constqp", 0);
        if (!e->cfg.kbps) av_dict_set_int(&o, "qp", q, 0);
    } else if (e->cfg.codec == BVC_AV1) {
        x->pix_fmt = AV_PIX_FMT_YUV420P; x->thread_count = 4;
        av_dict_set(&o, "usage", "realtime", 0); av_dict_set(&o, "cpu-used", "8", 0); av_dict_set(&o, "lag-in-frames", "0", 0);
        av_dict_set(&o, "row-mt", "1", 0); av_dict_set(&o, "tiles", "2x2", 0);
        if (!e->cfg.kbps) av_dict_set_int(&o, "crf", q / 4, 0);
    } else {
        x->pix_fmt = AV_PIX_FMT_YUV420P;
        x->thread_count = 0; x->slices = 4;
        av_dict_set(&o, "allow_skip_frames", "0", 0);
        if (e->cfg.kbps) av_dict_set(&o, "rc_mode", "bitrate", 0);
        else { av_dict_set(&o, "rc_mode", "off", 0); x->global_quality = FF_QP2LAMBDA * q; x->qmin = x->qmax = q; }
    }
    int r = avcodec_open2(x, c, &o);
    av_dict_free(&o);
    if (r < 0) {
        fail(err, n, "%s: %s", name, av_err2str(r));
        avcodec_free_context(&x); return -1;
    }
    avcodec_free_context(&e->ctx);
    e->ctx = x; e->opened_key = 1;
    return 0;
}

static int open_vaapi(bvc_encoder *e, char *err, size_t n) {
    const char *node = e->cfg.render_node ? e->cfg.render_node : DEFAULT_NODE;
    if (!have_va()) { fail(err, n, "libva isn't installed"); return -1; }
    int r = av_hwdevice_ctx_create(&e->dev, AV_HWDEVICE_TYPE_VAAPI, node, NULL, 0);
    if (r < 0) { fail(err, n, "VA-API on %s: %s", node, av_err2str(r)); return -1; }
    e->va = va_of(e->dev);
    e->pool = av_hwframe_ctx_alloc(e->dev);
    if (!e->pool) return -1;
    AVHWFramesContext *f = (AVHWFramesContext *)e->pool->data;
    f->format = AV_PIX_FMT_VAAPI; f->sw_format = AV_PIX_FMT_NV12;
    f->width = e->cfg.width; f->height = e->cfg.height; f->initial_pool_size = 4;
    if ((r = av_hwframe_ctx_init(e->pool)) < 0) { fail(err, n, "VA-API frames: %s", av_err2str(r)); return -1; }
    VAStatus s = vaCreateConfig(e->va, VAProfileNone, VAEntrypointVideoProc, NULL, 0, &e->vpp_cfg);
    if (s == VA_STATUS_SUCCESS)
        s = vaCreateContext(e->va, e->vpp_cfg, e->cfg.width, e->cfg.height, VA_PROGRESSIVE, NULL, 0, &e->vpp);
    if (s != VA_STATUS_SUCCESS) { fail(err, n, "VA-API colour conversion: %s", vaErrorStr(s)); return -1; }
    return open_ctx(e, err, n);
}

bvc_encoder *bvc_enc_open(const bvc_enc_config *cfg, char *err, size_t n) {
    if (cfg->width < 16 || cfg->height < 16 || (cfg->width | cfg->height) & 1 || cfg->codec < 0 || cfg->codec > BVC_AV1) {
        fail(err, n, "unsupported size or codec"); return NULL;
    }
    static const int order[] = { BVC_VAAPI, BVC_NVENC, BVC_SOFTWARE };
    char last[200] = "no encoder available";
    for (int i = 0; i < 3; i++) {
        if (cfg->backend != BVC_AUTO && cfg->backend != order[i]) continue;
        bvc_encoder *e = calloc(1, sizeof *e);
        if (!e) return NULL;
        e->cfg = *cfg; e->backend = order[i];
        if (cfg->render_node && !(e->cfg.render_node = e->node = strdup(cfg->render_node))) { free(e); return NULL; }
        if (e->cfg.kbps < 0) e->cfg.kbps = 0;
        if (!e->cfg.fps) e->cfg.fps = 60;
        e->vpp_cfg = VA_INVALID_ID; e->vpp = VA_INVALID_ID; e->rgb = VA_INVALID_SURFACE; e->img.image_id = VA_INVALID_ID;
        e->pkt = av_packet_alloc(); e->frame = av_frame_alloc();
        if (e->pkt && e->frame && (e->backend == BVC_VAAPI ? open_vaapi(e, last, sizeof last) : open_ctx(e, last, sizeof last)) == 0)
            return e;
        bvc_enc_close(e);
    }
    fail(err, n, "%s", last);
    return NULL;
}

static atomic_int av1_broke; /* AV1 stopped in the middle of a stream once. The next stream doesn't start with it again. */

bvc_encoder *bvc_enc_best(const bvc_enc_config *cfg, uint32_t codecs, char *err, size_t n) {
    static const struct { int codec, backend; } order[] = {
#ifdef BVC_TEST_AV1
        { BVC_AV1, BVC_SOFTWARE }, /* bvc_enc_open refuses it when bvc_test_soft is 0 */
#endif
        { BVC_AV1, BVC_VAAPI }, { BVC_AV1, BVC_NVENC }, { BVC_HEVC, BVC_VAAPI }, { BVC_HEVC, BVC_NVENC }, { BVC_H264, BVC_AUTO } };
    bvc_enc_config c = *cfg;
    fail(err, n, "no video format in common");
    for (size_t i = 0; i < sizeof order / sizeof *order; i++) {
        if (!(codecs >> order[i].codec & 1) || (order[i].codec == BVC_AV1 && atomic_load(&av1_broke))) continue;
        if (cfg->backend && order[i].backend && order[i].backend != cfg->backend) continue;
        c.codec = order[i].codec; c.backend = cfg->backend ? cfg->backend : order[i].backend; c.others = c.codec == BVC_AV1 ? codecs : 0;
        bvc_encoder *e = bvc_enc_open(&c, err, n);
        if (e) return e;
    }
    return NULL;
}

const char *bvc_enc_name(const bvc_encoder *e) { return e->ctx->codec->name; }

static int encode_once(bvc_encoder *e, int64_t pts, int key, bvc_packet *out) {
    AVFrame *f = e->frame;
    if (!f->buf[0]) return -1;
#ifdef BVC_TEST_AV1
    if (e->cfg.codec == BVC_AV1 && bvc_test_break && !--bvc_test_break) return -1;
#endif
    f->pts = pts;
    key |= e->opened_key;
    f->pict_type = key ? AV_PICTURE_TYPE_I : AV_PICTURE_TYPE_NONE;
    if (key) f->flags |= AV_FRAME_FLAG_KEY; else f->flags &= ~AV_FRAME_FLAG_KEY;
    f->colorspace = AVCOL_SPC_BT709; f->color_range = AVCOL_RANGE_MPEG;
    av_packet_unref(e->pkt);
    if (avcodec_send_frame(e->ctx, f) < 0 || avcodec_receive_packet(e->ctx, e->pkt) < 0) return -1;
    /* What a viewer would refuse isn't sent: the caller goes on in another format. */
    if (e->cfg.codec == BVC_AV1 && bv_av1_check(&e->av1, e->pkt->data, (size_t)e->pkt->size, (uint32_t)e->cfg.width, (uint32_t)e->cfg.height) != BV_AV1_OK) return -1;
    e->opened_key = 0;
    *out = (bvc_packet){ e->pkt->data, (size_t)e->pkt->size, pts, !!(e->pkt->flags & AV_PKT_FLAG_KEY), 1u << e->cfg.codec };
    return 0;
}

/* When AV1 stops working, the same picture goes out as a key frame in HEVC or H.264, and the stream carries on. */
static int encode(bvc_encoder *e, int64_t pts, int key, bvc_packet *out) {
    if (!e->frame->buf[0]) return -1;
    if (encode_once(e, pts, key, out) == 0) return 0;
    if (e->cfg.codec != BVC_AV1) return -1;
    for (int c = BVC_HEVC; c >= BVC_H264; c--) {
        if (!(e->cfg.others >> c & 1)) continue;
        e->cfg.codec = c;
        if (open_ctx(e, NULL, 0) == 0 && encode_once(e, pts, 1, out) == 0) { atomic_store(&av1_broke, 1); return 0; }
    }
    if (e->cfg.others) atomic_store(&av1_broke, 1);
    e->cfg.codec = BVC_AV1; e->dead = 1;
    return -1;
}

/* The device itself may be gone, after a GPU reset for example. Becomes a new encoder without AV1, on any device. */
static int renew(bvc_encoder *e) {
    if (!e->dead || !e->cfg.others) return -1;
    bvc_enc_config c = e->cfg; c.backend = BVC_AUTO;
    bvc_encoder *n = bvc_enc_best(&c, c.others & ~(1u << BVC_AV1), NULL, 0);
    if (!n) return -1;
    bvc_encoder old = *e; *e = *n; *n = old;
    bvc_enc_close(n);
    return 0;
}

/* Converts and scales an RGB surface into a fresh NV12 surface on the GPU. */
static int vpp(bvc_encoder *e, VASurfaceID src, int w, int h) {
    AVFrame *f = av_frame_alloc();
    if (!f || av_hwframe_get_buffer(e->pool, f, 0) < 0) { av_frame_free(&f); return -1; }
    VASurfaceID dst = (VASurfaceID)(uintptr_t)f->data[3];
    VARectangle sr = { 0, 0, (uint16_t)w, (uint16_t)h }, dr = { 0, 0, (uint16_t)e->cfg.width, (uint16_t)e->cfg.height };
    VAProcPipelineParameterBuffer p = {
        .surface = src, .surface_region = &sr, .output_region = &dr, .output_background_color = 0xff000000,
        .surface_color_standard = VAProcColorStandardBT709, .output_color_standard = VAProcColorStandardBT709,
        .input_color_properties.color_range = VA_SOURCE_RANGE_FULL,
        .output_color_properties.color_range = VA_SOURCE_RANGE_REDUCED,
        .filter_flags = (e->cfg.transform & 1 ? h == e->cfg.width && w == e->cfg.height
                                              : w == e->cfg.width && h == e->cfg.height) ? 0 : VA_FILTER_SCALING_HQ,
        .rotation_state = (uint32_t[]){ VA_ROTATION_NONE, VA_ROTATION_90, VA_ROTATION_180, VA_ROTATION_270 }[e->cfg.transform & 3],
        .mirror_state = e->cfg.transform & 4 ? VA_MIRROR_HORIZONTAL : VA_MIRROR_NONE,
    };
    VABufferID b = VA_INVALID_ID;
    VAStatus s = vaCreateBuffer(e->va, e->vpp, VAProcPipelineParameterBufferType, sizeof p, 1, &p, &b);
    if (s == VA_STATUS_SUCCESS && (s = vaBeginPicture(e->va, e->vpp, dst)) == VA_STATUS_SUCCESS) {
        s = vaRenderPicture(e->va, e->vpp, &b, 1);
        VAStatus t = vaEndPicture(e->va, e->vpp);
        if (s == VA_STATUS_SUCCESS) s = t;
    }
    if (b != VA_INVALID_ID) vaDestroyBuffer(e->va, b);
    if (s != VA_STATUS_SUCCESS) { av_frame_free(&f); return -1; }
    av_frame_free(&e->frame);
    e->frame = f;
    return 0;
}

static void drop_rgb(bvc_encoder *e) {
    if (e->img.image_id != VA_INVALID_ID) vaDestroyImage(e->va, e->img.image_id);
    if (e->rgb != VA_INVALID_SURFACE) vaDestroySurfaces(e->va, &e->rgb, 1);
    e->img.image_id = VA_INVALID_ID; e->rgb = VA_INVALID_SURFACE;
}

static int upload(bvc_encoder *e, const uint8_t *px, int stride, int w, int h, const bvc_rect *d, int nd) {
    if (e->rgb == VA_INVALID_SURFACE || e->rgb_w != w || e->rgb_h != h) {
        drop_rgb(e);
        VASurfaceAttrib a = { .type = VASurfaceAttribPixelFormat, .flags = VA_SURFACE_ATTRIB_SETTABLE,
                              .value = { .type = VAGenericValueTypeInteger, .value.i = VA_FOURCC_BGRX } };
        VAImageFormat fmt = { .fourcc = VA_FOURCC_BGRX, .byte_order = VA_LSB_FIRST, .bits_per_pixel = 32, .depth = 24,
                              .red_mask = 0xff0000, .green_mask = 0xff00, .blue_mask = 0xff };
        if (vaCreateSurfaces(e->va, VA_RT_FORMAT_RGB32, w, h, &e->rgb, 1, &a, 1) != VA_STATUS_SUCCESS) { e->rgb = VA_INVALID_SURFACE; return -1; }
        if (vaCreateImage(e->va, &fmt, w, h, &e->img) != VA_STATUS_SUCCESS) { e->img.image_id = VA_INVALID_ID; drop_rgb(e); return -1; }
        e->rgb_w = w; e->rgb_h = h; d = NULL;
    }
    bvc_rect all = { 0, 0, w, h };
    if (!d) { d = &all; nd = 1; }
    uint8_t *m;
    if (vaMapBuffer(e->va, e->img.buf, (void **)&m) != VA_STATUS_SUCCESS) return -1;
    m += e->img.offsets[0];
    for (int i = 0; i < nd; i++) {
        bvc_rect r = d[i];
        if (r.x < 0 || r.y < 0 || r.w <= 0 || r.h <= 0 || r.x + r.w > w || r.y + r.h > h) { vaUnmapBuffer(e->va, e->img.buf); return -1; }
        for (int y = r.y; y < r.y + r.h; y++)
            memcpy(m + (size_t)y * e->img.pitches[0] + r.x * 4, px + (size_t)y * stride + r.x * 4, (size_t)r.w * 4);
    }
    vaUnmapBuffer(e->va, e->img.buf);
    for (int i = 0; i < nd; i++)
        if (vaPutImage(e->va, e->rgb, e->img.image_id, d[i].x, d[i].y, d[i].w, d[i].h, d[i].x, d[i].y, d[i].w, d[i].h) != VA_STATUS_SUCCESS) return -1;
    return 0;
}

/* Undoes a wl_output transform in memory, for encoders without a GPU colour converter. */
static const uint8_t *turn(bvc_encoder *e, const uint8_t *px, int stride, int w, int h) {
    int t = e->cfg.transform, W = t & 1 ? h : w, H = t & 1 ? w : h;
    size_t need = (size_t)W * H * 4;
    if (e->turned_len < need) {
        free(e->turned); e->turned = malloc(need); e->turned_len = e->turned ? need : 0;
        if (!e->turned) return NULL;
    }
    for (int y = 0; y < h; y++) {
        const uint32_t *s = (const uint32_t *)(px + (size_t)y * stride);
        for (int x = 0; x < w; x++) {
            int X, Y;
            switch (t & 3) {
            case 0: X = x; Y = y; break;
            case 1: X = h - 1 - y; Y = x; break;
            case 2: X = w - 1 - x; Y = h - 1 - y; break;
            default: X = y; Y = w - 1 - x; break;
            }
            if (t & 4) X = W - 1 - X;
            ((uint32_t *)e->turned)[(size_t)Y * W + X] = s[x];
        }
    }
    return e->turned;
}

static int enc_pixels(bvc_encoder *e, const uint8_t *px, int stride, int w, int h,
                   const bvc_rect *d, int nd, int64_t pts, int key, bvc_packet *out) {
    if (w <= 0 || h <= 0 || stride < w * 4) return -1;
    if (e->backend == BVC_VAAPI) {
        if (upload(e, px, stride, w, h, d, nd) < 0 || vpp(e, e->rgb, w, h) < 0) return -1;
        return encode(e, pts, key, out);
    }
    if (e->cfg.transform) {
        if (!(px = turn(e, px, stride, w, h))) return -1;
        if (e->cfg.transform & 1) { int k = w; w = h; h = k; }
        stride = w * 4;
    }
    AVFrame *f = av_frame_alloc();
    if (!f) return -1;
    f->format = e->ctx->pix_fmt; f->width = e->cfg.width; f->height = e->cfg.height;
    if (av_frame_get_buffer(f, 0) < 0) { av_frame_free(&f); return -1; }
    if (!e->sws || e->sws_w != w || e->sws_h != h) {
        sws_freeContext(e->sws);
        e->sws = sws_getContext(w, h, AV_PIX_FMT_BGR0, f->width, f->height, f->format,
                                w == f->width && h == f->height ? SWS_POINT : SWS_BICUBIC, NULL, NULL, NULL);
        if (!e->sws) { av_frame_free(&f); return -1; }
        const int *k = sws_getCoefficients(SWS_CS_ITU709);
        sws_setColorspaceDetails(e->sws, k, 1, k, f->format == AV_PIX_FMT_BGR0, 0, 1 << 16, 1 << 16);
        e->sws_w = w; e->sws_h = h;
    }
    sws_scale(e->sws, &px, &stride, 0, h, f->data, f->linesize);
    av_frame_free(&e->frame);
    e->frame = f;
    return encode(e, pts, key, out);
}

int bvc_enc_pixels(bvc_encoder *e, const uint8_t *px, int stride, int w, int h,
                   const bvc_rect *d, int nd, int64_t pts, int key, bvc_packet *out) {
    if (enc_pixels(e, px, stride, w, h, d, nd, pts, key, out) == 0) return 0;
    return renew(e) < 0 ? -1 : enc_pixels(e, px, stride, w, h, NULL, 0, pts, 1, out);
}

static int enc_dmabuf(bvc_encoder *e, const bvc_dmabuf *b, int64_t pts, int key, bvc_packet *out) {
    if (e->backend != BVC_VAAPI || b->planes < 1 || b->planes > 4) return -1;
    VADRMPRIMESurfaceDescriptor s = { .fourcc = b->fourcc == 0x34325258 /* XR24 */ ? VA_FOURCC_BGRX :
                                                b->fourcc == 0x34325241 /* AR24 */ ? VA_FOURCC_BGRA :
                                                b->fourcc == 0x34324258 /* XB24 */ ? VA_FOURCC_RGBX :
                                                b->fourcc == 0x34324241 /* AB24 */ ? VA_FOURCC_RGBA :
                                                b->fourcc == 0x30335258 /* XR30 */ ? VA_FOURCC_X2R10G10B10 :
                                                b->fourcc == 0x30334258 /* XB30 */ ? VA_FOURCC_X2B10G10R10 : 0,
                                      .width = b->width, .height = b->height, .num_layers = 1 };
    if (!s.fourcc) return -1;
    int deep = b->fourcc == 0x30335258 || b->fourcc == 0x30334258;
    s.layers[0].drm_format = b->fourcc; s.layers[0].num_planes = b->planes;
    for (int i = 0; i < b->planes; i++) {
        int o = 0;
        while (o < (int)s.num_objects && s.objects[o].fd != b->fd[i]) o++;
        if (o == (int)s.num_objects) {
            off_t sz = lseek(b->fd[i], 0, SEEK_END);
            if (sz <= 0) return -1;
            s.objects[o].fd = b->fd[i]; s.objects[o].size = (uint32_t)sz; s.objects[o].drm_format_modifier = b->modifier;
            s.num_objects++;
        }
        s.layers[0].object_index[i] = o; s.layers[0].offset[i] = b->offset[i]; s.layers[0].pitch[i] = b->stride[i];
    }
    VASurfaceAttrib a[2] = {
        { .type = VASurfaceAttribMemoryType, .flags = VA_SURFACE_ATTRIB_SETTABLE,
          .value = { .type = VAGenericValueTypeInteger, .value.i = VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2 } },
        { .type = VASurfaceAttribExternalBufferDescriptor, .flags = VA_SURFACE_ATTRIB_SETTABLE,
          .value = { .type = VAGenericValueTypePointer, .value.p = &s } } };
    VASurfaceID in;
    if (vaCreateSurfaces(e->va, deep ? VA_RT_FORMAT_RGB32_10 : VA_RT_FORMAT_RGB32, b->width, b->height, &in, 1, a, 2) != VA_STATUS_SUCCESS) return -1;
    int r = vpp(e, in, b->width, b->height);
    /* The capture buffer goes back to the compositor when we return, so finish reading it first. */
    if (r == 0) vaSyncSurface(e->va, (VASurfaceID)(uintptr_t)e->frame->data[3]);
    vaDestroySurfaces(e->va, &in, 1);
    return r < 0 ? -1 : encode(e, pts, key, out);
}

int bvc_enc_dmabuf(bvc_encoder *e, const bvc_dmabuf *b, int64_t pts, int key, bvc_packet *out) {
    if (enc_dmabuf(e, b, pts, key, out) == 0) return 0;
    return renew(e) < 0 ? -1 : enc_dmabuf(e, b, pts, 1, out);
}

int bvc_enc_repeat(bvc_encoder *e, int64_t pts, int key, bvc_packet *out) { return encode(e, pts, key, out); }

int bvc_enc_set_rate(bvc_encoder *e, int kbps, int quality) {
    if (kbps < 0) kbps = 0; /* back to constant quality */
    if (kbps == e->cfg.kbps && quality == e->cfg.quality) return 0;
    bvc_enc_config old = e->cfg;
    e->cfg.kbps = kbps; e->cfg.quality = quality;
    if (open_ctx(e, NULL, 0) == 0) return 0;
    e->cfg = old;
    return -1;
}

void bvc_enc_close(bvc_encoder *e) {
    if (!e) return;
    avcodec_free_context(&e->ctx);
    av_frame_free(&e->frame); av_packet_free(&e->pkt); sws_freeContext(e->sws);
    if (e->va) {
        drop_rgb(e);
        if (e->vpp != VA_INVALID_ID) vaDestroyContext(e->va, e->vpp);
        if (e->vpp_cfg != VA_INVALID_ID) vaDestroyConfig(e->va, e->vpp_cfg);
    }
    av_buffer_unref(&e->pool); av_buffer_unref(&e->dev);
    free(e->turned); free(e->node); free(e);
}

/* ---------------------------------------------------------------- decoder */

struct bvc_decoder {
    AVCodecContext *ctx;
    AVBufferRef *dev;
    AVPacket *pkt;
    AVFrame *cur, *next, *drm, *cpu, *planar;
    struct SwsContext *sws; int sws_w, sws_h;
    int want_key;
    int64_t limit;              /* pixels in one picture */
    uint32_t w, h;              /* the size announced */
    int codec; bv_av1 av1;
    atomic_llong held;          /* bytes of software pictures not yet given back */
};

/* The stream comes from another computer, so it doesn't get to choose how much memory it takes:
 * no picture beyond 8K or beyond the size announced for it, and no more than eight of them at once. */
#define ALIGNED(n) (((int64_t)(n) + 63) & ~63LL)
#define MOST_PIXELS (ALIGNED(7680) * ALIGNED(4320))

typedef struct { AVBufferRef *real; bvc_decoder *d; long long size; } held_buf;
static void give_back(void *opaque, uint8_t *data) {
    held_buf *h = opaque;
    atomic_fetch_sub(&h->d->held, h->size); av_buffer_unref(&h->real); free(h);
}
static int get_picture(AVCodecContext *c, AVFrame *f, int flags) {
    bvc_decoder *d = c->opaque;
    int r = avcodec_default_get_buffer2(c, f, flags);
    if (r < 0 || f->format == AV_PIX_FMT_VAAPI) return r;
    long long size = 0;
    for (int i = 0; i < AV_NUM_DATA_POINTERS && f->buf[i]; i++) size += (long long)f->buf[i]->size;
    held_buf *h = malloc(sizeof *h); AVBufferRef *b = NULL;
    if (h) { *h = (held_buf){ f->buf[0], d, size }; b = av_buffer_create(f->buf[0]->data, f->buf[0]->size, give_back, h, 0); }
    if (!b) { free(h); av_frame_unref(f); return AVERROR(ENOMEM); }
    f->buf[0] = b;
    if (atomic_fetch_add(&d->held, size) + size > d->limit * 12 + (32 << 20)) { av_frame_unref(f); return AVERROR(ENOMEM); }
    return 0;
}

static enum AVPixelFormat pick_format(AVCodecContext *c, const enum AVPixelFormat *f) {
    enum AVPixelFormat sw = AV_PIX_FMT_NONE;
    /* Every host sends 8-bit 4:2:0. The GPU would take more, but in a layout the drawing code doesn't expect. */
    if (c->sw_pix_fmt != AV_PIX_FMT_YUV420P && c->sw_pix_fmt != AV_PIX_FMT_YUVJ420P) return sw;
    if ((int64_t)c->coded_width * c->coded_height > c->max_pixels) return sw;
    for (; *f != AV_PIX_FMT_NONE; f++) {
        if (*f == AV_PIX_FMT_VAAPI && c->hw_device_ctx) return *f;
        if (*f == AV_PIX_FMT_YUV420P || *f == AV_PIX_FMT_YUVJ420P) sw = *f;
    }
    return sw;
}

bvc_decoder *bvc_dec_open(int codec, int backend, const char *node, char *err, size_t n) {
    bvc_decoder *d = calloc(1, sizeof *d);
    const AVCodec *c = avcodec_find_decoder_by_name(codec == BVC_AV1 ? "av1" : codec == BVC_HEVC ? "hevc" : codec == BVC_H264 ? "h264" : "");
    if (!d || !c) { free(d); fail(err, n, "no decoder in this build"); return NULL; }
    int r = 0;
    d->codec = codec;
    if (codec == BVC_AV1) backend = BVC_VAAPI; /* FFmpeg's own AV1 decoder needs a GPU */
    if (backend != BVC_SOFTWARE) {
        r = have_va() ? 0 : AVERROR(ENOSYS);
        if (r == 0) r = av_hwdevice_ctx_create(&d->dev, AV_HWDEVICE_TYPE_VAAPI, node ? node : DEFAULT_NODE, NULL, 0);
        if (r < 0 && backend == BVC_VAAPI) { fail(err, n, "VA-API: %s", av_err2str(r)); bvc_dec_close(d); return NULL; }
    }
    d->ctx = avcodec_alloc_context3(c); d->pkt = av_packet_alloc();
    d->cur = av_frame_alloc(); d->next = av_frame_alloc(); d->drm = av_frame_alloc();
    d->cpu = av_frame_alloc(); d->planar = av_frame_alloc();
    if (!d->ctx || !d->pkt || !d->cur || !d->next || !d->drm || !d->cpu || !d->planar) { bvc_dec_close(d); return NULL; }
    d->ctx->flags |= AV_CODEC_FLAG_LOW_DELAY;
    d->ctx->flags2 |= AV_CODEC_FLAG2_FAST;
    d->ctx->thread_type = FF_THREAD_SLICE;      /* frame threads would add a frame of delay each */
    d->ctx->thread_count = d->dev ? 1 : 4;
    d->ctx->get_format = pick_format; d->ctx->get_buffer2 = get_picture; d->ctx->opaque = d;
    d->ctx->max_pixels = d->limit = MOST_PIXELS;
    d->ctx->extra_hw_frames = 4;
    if (d->dev) d->ctx->hw_device_ctx = av_buffer_ref(d->dev);
    if ((r = avcodec_open2(d->ctx, c, NULL)) < 0) { fail(err, n, "decoder: %s", av_err2str(r)); bvc_dec_close(d); return NULL; }
    d->want_key = 1;
    return d;
}

void bvc_dec_expect(bvc_decoder *d, uint32_t w, uint32_t h) {
    int64_t n = w && h && w <= 16384 && h <= 16384 ? ALIGNED(w) * ALIGNED(h) : 0;
    d->ctx->max_pixels = d->limit = n > 0 && n < MOST_PIXELS ? n : MOST_PIXELS;
    d->w = w; d->h = h;
}

int bvc_dec_av1(const char *node) {
    bvc_decoder *d = bvc_dec_open(BVC_AV1, BVC_VAAPI, node, NULL, 0); bvc_frame f; int ok = 0;
    if (!d) return 0;
    bvc_dec_expect(d, BV_AV1_PROBE_W, BV_AV1_PROBE_H);
    ok = bvc_dec_packet(d, bv_av1_probe, sizeof bv_av1_probe, 0, &f) == 1 && bvc_dec_is_hw(d);
    bvc_dec_close(d);
    return ok;
}

int bvc_dec_is_hw(const bvc_decoder *d) { return d->cur->format == AV_PIX_FMT_VAAPI; }

static void describe(const AVFrame *f, bvc_frame *o) {
    o->width = f->width; o->height = f->height; o->pts = f->pts;
    o->full_range = f->color_range == AVCOL_RANGE_JPEG;
    o->bt601 = f->colorspace == AVCOL_SPC_SMPTE170M || f->colorspace == AVCOL_SPC_BT470BG;
}

int bvc_dec_packet(bvc_decoder *d, const uint8_t *data, size_t size, int64_t pts, bvc_frame *out) {
    if (!size || size > 64u << 20) return -1;
    if (d->codec == BVC_AV1 && bv_av1_check(&d->av1, data, size, d->w, d->h) != BV_AV1_OK) { d->want_key = 1; return -1; }
    if (av_new_packet(d->pkt, (int)size) < 0) return -1;
    memcpy(d->pkt->data, data, size);
    d->pkt->pts = pts;
    int r = avcodec_send_packet(d->ctx, d->pkt), got = 0, bad = r < 0;
    av_packet_unref(d->pkt);
    while (avcodec_receive_frame(d->ctx, d->next) == 0) {
        if (d->next->flags & AV_FRAME_FLAG_KEY) d->want_key = 0;
        if (d->want_key || (int64_t)d->next->width * d->next->height > d->limit || d->next->decode_error_flags || (d->next->flags & AV_FRAME_FLAG_CORRUPT)) {
            bad = 1; av_frame_unref(d->next); continue;
        }
        av_frame_unref(d->cur); av_frame_move_ref(d->cur, d->next); got = 1;
    }
    if (bad) { d->want_key = 1; memset(&d->av1, 0, sizeof d->av1); return -1; }
    if (!got) return 0;
    memset(out, 0, sizeof *out);
    /* AV1 encoders on some GPUs round the size up. Only the part that was announced is the picture. */
    if (d->codec == BVC_AV1) { d->cur->width = (int)(d->w & ~1u) < d->cur->width ? (int)(d->w & ~1u) : d->cur->width; d->cur->height = (int)(d->h & ~1u) < d->cur->height ? (int)(d->h & ~1u) : d->cur->height; }
    describe(d->cur, out);
    if (d->cur->format != AV_PIX_FMT_VAAPI) {
        for (int i = 0; i < 3; i++) { out->plane[i] = d->cur->data[i]; out->stride[i] = d->cur->linesize[i]; }
        return 1;
    }
    av_frame_unref(d->drm);
    d->drm->format = AV_PIX_FMT_DRM_PRIME;
    if (av_hwframe_map(d->drm, d->cur, AV_HWFRAME_MAP_READ) < 0) return bvc_dec_download(d, out) == 0 ? 1 : -1;
    const AVDRMFrameDescriptor *p = (const AVDRMFrameDescriptor *)d->drm->data[0];
    out->hw = 1; out->dma.width = out->width; out->dma.height = out->height;
    out->dma.fourcc = 0x3231564e; /* NV12 */
    out->dma.modifier = p->objects[0].format_modifier;
    for (int l = 0; l < p->nb_layers; l++)
        for (int i = 0; i < p->layers[l].nb_planes && out->dma.planes < 4; i++) {
            int k = out->dma.planes++;
            out->dma.fd[k] = p->objects[p->layers[l].planes[i].object_index].fd;
            out->dma.offset[k] = (uint32_t)p->layers[l].planes[i].offset;
            out->dma.stride[k] = (uint32_t)p->layers[l].planes[i].pitch;
        }
    return 1;
}

int bvc_dec_download(bvc_decoder *d, bvc_frame *out) {
    AVFrame *f = d->cur;
    if (!f->buf[0]) return -1;
    if (f->format == AV_PIX_FMT_VAAPI) {
        av_frame_unref(d->cpu);
        if (av_hwframe_transfer_data(d->cpu, f, 0) < 0) return -1;
        if (!d->sws || d->sws_w != f->width || d->sws_h != f->height) {
            sws_freeContext(d->sws);
            d->sws = sws_getContext(f->width, f->height, d->cpu->format, f->width, f->height, AV_PIX_FMT_YUV420P, SWS_POINT, NULL, NULL, NULL);
            av_frame_unref(d->planar);
            d->planar->format = AV_PIX_FMT_YUV420P; d->planar->width = f->width; d->planar->height = f->height;
            if (!d->sws || av_frame_get_buffer(d->planar, 0) < 0) return -1;
            d->sws_w = f->width; d->sws_h = f->height;
        }
        sws_scale(d->sws, (const uint8_t *const *)d->cpu->data, d->cpu->linesize, 0, f->height, d->planar->data, d->planar->linesize);
        f = d->planar;
    }
    memset(out, 0, sizeof *out);
    describe(d->cur, out);
    for (int i = 0; i < 3; i++) { out->plane[i] = f->data[i]; out->stride[i] = f->linesize[i]; }
    return 0;
}

void bvc_dec_close(bvc_decoder *d) {
    if (!d) return;
    av_frame_free(&d->drm); av_frame_free(&d->cur); av_frame_free(&d->next); av_frame_free(&d->cpu); av_frame_free(&d->planar);
    av_packet_free(&d->pkt); avcodec_free_context(&d->ctx); sws_freeContext(d->sws); av_buffer_unref(&d->dev);
    free(d);
}

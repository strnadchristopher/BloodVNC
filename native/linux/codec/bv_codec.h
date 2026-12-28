/* Shared Linux video codec for BloodVNC: low-latency H.264/HEVC encode and decode.
 * Hardware through VA-API or NVENC, software through OpenH264 and FFmpeg's decoders.
 * One thread per handle. Every encoded frame comes back at once: no B-frames, no lookahead. */
#ifndef BV_CODEC_H_
#define BV_CODEC_H_
#include <stddef.h>
#include <stdint.h>

enum { BVC_H264 = 0, BVC_HEVC = 1 };
enum { BVC_AUTO = 0, BVC_SOFTWARE = 1, BVC_VAAPI = 2, BVC_NVENC = 3 };

/* A captured GPU buffer. The fds stay owned by the caller and only need to live for the call. */
typedef struct {
    int width, height, planes;
    uint32_t fourcc;     /* DRM_FORMAT_* */
    uint64_t modifier;   /* DRM_FORMAT_MOD_* */
    int fd[4];
    uint32_t offset[4], stride[4];
} bvc_dmabuf;

typedef struct { int x, y, w, h; } bvc_rect;

typedef struct {
    int codec, backend;       /* BVC_* */
    int width, height;        /* encoded size; inputs of another size are scaled on the GPU */
    int fps, kbps;            /* kbps 0: constant quality at `quality` */
    int quality;              /* quantiser 1..51, lower is better; 0 picks the default */
    const char *render_node;  /* NULL: /dev/dri/renderD128. Must be the capture GPU for DMA-BUF. */
    int transform;            /* wl_output transform (0..7) of the input, undone so the video is upright.
                               * width and height above are the upright size. */
} bvc_enc_config;

typedef struct { const uint8_t *data; size_t size; int64_t pts; int key; } bvc_packet;

typedef struct bvc_encoder bvc_encoder;
bvc_encoder *bvc_enc_open(const bvc_enc_config *cfg, char *err, size_t errlen);
const char *bvc_enc_name(const bvc_encoder *e);
/* BGRX pixels. `damage` (may be NULL) limits the upload to what changed since the last call.
 * 0 on success; the packet is valid until the next call on this encoder. */
int bvc_enc_pixels(bvc_encoder *e, const uint8_t *bgrx, int stride, int w, int h,
                   const bvc_rect *damage, int ndamage, int64_t pts, int force_key, bvc_packet *out);
/* Zero-copy: colour conversion and encode both happen on the GPU. */
int bvc_enc_dmabuf(bvc_encoder *e, const bvc_dmabuf *buf, int64_t pts, int force_key, bvc_packet *out);
/* Encodes the previous picture again: a keyframe for a new viewer, or a sharper still. */
int bvc_enc_repeat(bvc_encoder *e, int64_t pts, int force_key, bvc_packet *out);
int bvc_enc_set_rate(bvc_encoder *e, int kbps, int quality); /* next frame is a keyframe */
void bvc_enc_close(bvc_encoder *e);

typedef struct {
    int width, height, hw;
    int64_t pts;
    int full_range, bt601;
    const uint8_t *plane[3];  /* hw == 0: planar 4:2:0 */
    int stride[3];
    bvc_dmabuf dma;           /* hw == 1: NV12; valid until the next decode or close */
} bvc_frame;

typedef struct bvc_decoder bvc_decoder;
bvc_decoder *bvc_dec_open(int codec, int backend, const char *render_node, char *err, size_t errlen);
/* The size announced for the next packet. A stream with larger pictures is refused. */
void bvc_dec_expect(bvc_decoder *d, uint32_t w, uint32_t h);
/* 1: `out` holds the newest frame; 0: nothing to show yet; -1: damaged stream, ask for a keyframe. */
int bvc_dec_packet(bvc_decoder *d, const uint8_t *data, size_t size, int64_t pts, bvc_frame *out);
/* Copies the last frame to planar 4:2:0 in memory, for renderers that can't import a DMA-BUF. */
int bvc_dec_download(bvc_decoder *d, bvc_frame *out);
int bvc_dec_is_hw(const bvc_decoder *d);
void bvc_dec_close(bvc_decoder *d);
#endif

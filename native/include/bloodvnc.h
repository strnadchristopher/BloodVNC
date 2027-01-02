/* BloodVNC native ABI, version 2. Owned by Core.
 *
 * One static library per platform implements this header. Blood calls it; it never calls back.
 * Rules
 *  - Every function returns int32_t: >= 0 is success (often a count or length), < 0 is a BV_E_* code.
 *  - Handles are non-zero uint64_t values. 0 is never valid.
 *  - Text is UTF-8 passed as (pointer, length), without a NUL. Output text goes to (buf, cap); the
 *    return value is the length. BV_E_SPACE means cap was too small.
 *  - Calls with timeout_ms block at most that long and return 0 when nothing happened. They must
 *    sleep in the kernel, never spin.
 *  - Structs are flat, naturally aligned, little-endian, with no hidden padding.
 *  - Never log or store typed keys, clipboard contents, credentials or screen contents.
 *  - Load optional system libraries at run time, so a missing one gives BV_E_UNSUPPORTED, not a
 *    program that won't start.
 */
#ifndef BLOODVNC_H
#define BLOODVNC_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

#define BV_ABI_VERSION 2

enum {
  BV_E_FAIL = -1,        /* unspecified; see bv_last_error */
  BV_E_UNSUPPORTED = -2, /* this platform or machine can't */
  BV_E_PERMISSION = -3,  /* the user must approve something in the OS */
  BV_E_SPACE = -4,       /* buffer too small */
  BV_E_GONE = -5,        /* target, stream or window no longer exists */
  BV_E_INVALID = -6,
  BV_E_AGAIN = -7        /* temporary, e.g. screen locked or display asleep */
};

/* The calling thread's last failure as readable text. No private data. */
int32_t bv_last_error(uint8_t *buf, size_t cap);
int32_t bv_abi_version(void);

/* ---- Codecs ------------------------------------------------------------------------------ */
enum { BV_CODEC_H264 = 1, BV_CODEC_HEVC = 2, BV_CODEC_AV1 = 4 }; /* also used as mask bits */
#define BV_CODEC_H264_FIRST 0x100 /* only from bv_view_codecs: ask for H.264 alone, and the rest if no picture comes */

enum {
  BV_FRAME_KEY = 1u << 0,
  BV_FRAME_FULL_RANGE = 1u << 1, /* otherwise BT.709 limited */
  BV_FRAME_444 = 1u << 2,
  BV_FRAME_RESIZED = 1u << 3     /* first frame at a new size; always also KEY */
};

/* 48 bytes. One complete access unit, Annex B, no B-frames, decodable on its own or from earlier
 * frames of the same stream. */
typedef struct bv_frame {
  uint64_t id;         /* 1, 2, 3 ... per stream */
  uint64_t capture_ns; /* host monotonic clock when the pixels were captured */
  uint64_t encode_ns;  /* time spent in capture conversion + encode */
  uint32_t width, height;
  uint32_t codec;      /* one BV_CODEC_* */
  uint32_t flags;      /* BV_FRAME_* */
  uint32_t ref_id_lo;  /* low 32 bits of the frame this one references, 0 for a key frame */
  uint32_t reserved;
} bv_frame;

/* ---- Input ------------------------------------------------------------------------------- */
enum {
  BV_IN_MOVE = 1,    /* x, y */
  BV_IN_BUTTON = 2,  /* code: 1 left 2 middle 3 right 4 back 5 forward; value 1 down, 0 up; x, y */
  BV_IN_SCROLL = 3,  /* x, y: 1/120 of a wheel notch, positive right and down */
  BV_IN_KEY = 4,     /* code: USB HID usage (page 7), a physical key; value 1 down, 0 up, 2 repeat */
  BV_IN_TEXT = 5,    /* code: one Unicode scalar, for IME or pasted text */
  BV_IN_RELEASE_ALL = 6, /* release every held key and button, and undo what the viewer did to the locks; sent on blur and disconnect */
  BV_IN_REL_MOVE = 7, /* x, y: raw mouse counts since the last one, 16.16 fixed point, no acceleration
                      * added and not scaled by picture or display size. Add pending ones, never drop one. */
  BV_IN_LOCKS = 8    /* code: the BV_LOCK_* that are on at the viewer; value: the ones it knows about. Sent when the window gets
                      * the keyboard and before each key press, so the host's locks can't drift from the viewer's. */
};
enum { BV_LOCK_CAPS = 1, BV_LOCK_NUM = 2, BV_LOCK_SCROLL = 4 };
enum { BV_IN_NO_POS = 1u << 0 }; /* on BUTTON and SCROLL: ignore x, y as a position and leave the pointer where it is.
                                  * SCROLL still scrolls by its x, y. */
/* 24 bytes. Absolute x and y are 0..65535 across the video image, whatever its pixel size. */
typedef struct bv_input {
  uint32_t type, code;
  int32_t x, y, value;
  uint32_t flags; /* BV_IN_NO_POS or 0 */
} bv_input;

/* ---- Host: what this machine can show, and streams of it ---------------------------------- */
/* Open the backend. Picks the right one for the running session. */
int32_t bv_host_open(void);
void    bv_host_close(void);

/* JSON, see docs/ARCHITECTURE.md "Session list". */
int32_t bv_host_sessions(uint8_t *buf, size_t cap);
/* Blocks until the session list may have changed. 1 changed, 0 timeout. */
int32_t bv_host_sessions_wait(uint32_t timeout_ms);

enum { BV_TARGET_DESKTOP = 0, BV_TARGET_MONITOR = 1, BV_TARGET_WORKSPACE = 2, BV_TARGET_LOGIN = 3 };
enum {
  BV_STREAM_DETACHED = 1u << 0, /* use the client's size without changing what local screens show */
  BV_STREAM_CURSOR_IN_VIDEO = 1u << 1,
  BV_STREAM_PREFER_444 = 1u << 2
};
/* 48 bytes */
typedef struct bv_stream_config {
  int64_t  target_id;     /* the id from the session list; ignored for DESKTOP */
  uint32_t target_kind;
  uint32_t flags;
  uint32_t width, height; /* wanted size in pixels, 0 = the target's own */
  uint32_t max_fps;       /* 0 = the target's refresh rate */
  uint32_t bitrate_kbps;  /* 0 = pick */
  uint32_t codecs;        /* mask the client can decode */
  uint32_t scale_milli;   /* wanted UI scale * 1000, 0 = unchanged */
  uint32_t reserved[2];
} bv_stream_config;

int32_t bv_host_stream_start(const bv_stream_config *cfg, uint64_t *stream);
/* Waits for the screen to change, then captures the NEWEST picture, encodes it and writes it to buf.
 * Never queues. Returns its length, or 0 on timeout. An unchanged screen must cost nothing.
 * BV_E_SPACE leaves the frame pending; call again with a larger buffer (info says nothing yet). */
int32_t bv_host_stream_next(uint64_t stream, uint32_t timeout_ms, bv_frame *info, uint8_t *buf, size_t cap);
/* The client lost everything after last_good_id (0 = needs a key frame). Prefer an older reference
 * over a key frame if the encoder can. Any thread. */
int32_t bv_host_stream_recover(uint64_t stream, uint64_t last_good_id);
/* 0 keeps the current value. A bitrate of UINT32_MAX goes back to the host's own pick. Any thread. */
int32_t bv_host_stream_tune(uint64_t stream, uint32_t bitrate_kbps, uint32_t max_fps);
/* Also restores any monitor or workspace the stream borrowed. */
int32_t bv_host_stream_stop(uint64_t stream);

/* 40 bytes */
typedef struct bv_cursor {
  uint64_t serial;     /* changes when the image changes */
  int32_t  x, y;       /* 0..65535 across the video; hot spot position */
  uint32_t visible;
  uint32_t width, height, hot_x, hot_y;
  uint32_t reserved;
} bv_cursor;
/* Waits for a cursor change. Returns image bytes written (BGRA, premultiplied, width*height*4) when
 * serial differs from known_serial, 1 when only position or visibility changed, 0 on timeout. */
int32_t bv_host_cursor(uint64_t stream, uint32_t timeout_ms, uint64_t known_serial, bv_cursor *info, uint8_t *buf, size_t cap);

/* Calls may come from different threads, but never two at once while a viewer is connected. */
int32_t bv_host_input(uint64_t stream, const bv_input *events, size_t count);

/* What this stream's screen can do right now, as a mask. Asked about four times a second, so answer
 * from memory and never wait. 0 for a stream that has stopped. Optional: a library without it counts as 0 (native/common/runtime.c). */
enum { BV_FEATURE_RELATIVE = 1u << 0 }; /* takes BV_IN_REL_MOVE and obeys BV_IN_NO_POS */
int32_t bv_host_features(uint64_t stream);

/* Show or clear the "someone is connected" sign. who = "" clears it. */
int32_t bv_host_presence(const uint8_t *who, size_t len);
/* Asked for only when bv_host_presence fails: keep this picture (BGRA, premultiplied, drawn at twice normal
 * size) at the middle of the top edge of every monitor, above all windows, letting clicks through, until a
 * call with w = 0. Optional: a library without it can't show one (native/common/runtime.c). */
int32_t bv_host_sign(uint32_t w, uint32_t h, const uint8_t *bgra, size_t len);

/* ---- Clipboard, both ends. UTF-8 text in v1. ---------------------------------------------- */
/* Waits for a clipboard change not made by bv_clipboard_set. Returns the text length or 0. */
int32_t bv_clipboard_next(uint32_t timeout_ms, uint8_t *buf, size_t cap);
int32_t bv_clipboard_set(const uint8_t *text, size_t len);

/* ---- View: one native window that decodes and shows a stream ------------------------------ */
/* open, poll and close run on the process's main thread. submit, cursor, overlay and stats may run
 * on any thread. */
/* AV1 is off until this is called with 1, before anything else here. While it's off, bv_view_codecs leaves AV1 out
 * and doesn't try the GPU with it. */
void bv_view_allow_av1(int32_t on);
int32_t bv_view_codecs(void); /* mask this machine can decode, hardware first */

enum {
  BV_VIEW_FULLSCREEN = 1u << 0,
  BV_VIEW_GRAB_KEYS = 1u << 1,
  BV_VIEW_HIDDEN = 1u << 2,
  BV_VIEW_CAPTURE = 1u << 3 /* hide and hold the local pointer, send BV_IN_REL_MOVE instead of BV_IN_MOVE,
                             * and put BV_IN_NO_POS on buttons and wheel */
};
/* 32 bytes */
typedef struct bv_view_config {
  uint32_t width, height; /* first client-area size in pixels, 0 = pick */
  uint32_t codec;
  uint32_t flags;
  uint32_t reserved[4];
} bv_view_config;
int32_t bv_view_open(const bv_view_config *cfg, const uint8_t *title, size_t title_len, uint64_t *view);
/* Decode, and present at once if it is still the newest. Returns 0, or BV_E_AGAIN when the decoder
 * needs a key frame. Never waits for vsync on the caller's thread. */
int32_t bv_view_submit(uint64_t view, const bv_frame *info, const uint8_t *data, size_t len);

enum {
  BV_EV_INPUT = 1,      /* input holds a bv_input */
  BV_EV_RESIZE = 2,     /* a, b: client area in pixels; c: scale * 1000 */
  BV_EV_CLOSE = 3,
  BV_EV_FOCUS = 4,      /* a: 1 gained, 0 lost */
  BV_EV_OVERLAY = 5,    /* pointer inside the overlay; a, b: pixel in it; c: 0 move 1 down 2 up 3 leave */
  BV_EV_HOTKEY = 6,     /* a: 1 show the bar, 2 toggle full screen, 3 disconnect, 4 please capture the mouse.
                         * The shortcut pressed while captured frees the mouse at once and sends only CAPTURE 0. */
  BV_EV_NEED_KEY = 7,   /* decoder reset, ask the host to recover */
  BV_EV_CAPTURE = 8,    /* a: 1 on, 0 off; b, when off: 1 user, 2 focus lost, 3 error, 4 bv_view_set. The mouse
                         * is already free when "off" arrives, and RELEASE_ALL came before it. */
  BV_EV_FULLSCREEN = 9  /* a: 1 on, 0 off. Every change, also ones the system or the window's own button made */
};
/* 40 bytes */
typedef struct bv_event {
  uint32_t type;
  int32_t a, b, c;
  bv_input input;
} bv_event;
/* Pumps the window and returns how many events were written. */
int32_t bv_view_poll(uint64_t view, uint32_t timeout_ms, bv_event *events, size_t max);
/* The full set of BV_VIEW_* wanted; act only on bits that differ from the window's real state. Main thread.
 * Capture can end by itself. A flag that says CAPTURE again must not bring it back without a call.
 * CAPTURE without focus gives BV_E_AGAIN, and BV_E_UNSUPPORTED where it can't work; other bits still apply. */
int32_t bv_view_set(uint64_t view, uint32_t flags);
int32_t bv_view_title(uint64_t view, const uint8_t *title, size_t len);
/* The remote pointer, drawn as the local OS cursor so it moves with no network delay. */
int32_t bv_view_cursor(uint64_t view, const bv_cursor *info, const uint8_t *bgra, size_t len);
/* A small BGRA (premultiplied) picture over the video, in window pixels. w = 0 removes it. */
int32_t bv_view_overlay(uint64_t view, int32_t x, int32_t y, uint32_t w, uint32_t h, const uint8_t *bgra, size_t len);
/* 48 bytes */
typedef struct bv_view_stats {
  uint64_t last_id;
  uint64_t decode_ns;      /* last frame */
  uint64_t present_ns;     /* submit to present returned, last frame */
  uint64_t presented_at_ns;/* local monotonic clock */
  uint64_t dropped;
  uint32_t hardware;       /* 1 when decoding on the GPU */
  uint32_t reserved;
} bv_view_stats;
int32_t bv_view_get_stats(uint64_t view, bv_view_stats *out);
int32_t bv_view_close(uint64_t view);

/* ---- Shell: tray, start at login, system service ------------------------------------------ */
int32_t bv_shell_tray_open(const uint8_t *title, size_t len);
/* JSON: {"status":"idle|connected|attention","items":[{"id":1,"text":"Open BloodVNC"},{"id":0}]}
 * id 0 is a separator. */
int32_t bv_shell_tray_set(const uint8_t *json, size_t len);
/* Main thread. Returns the chosen item id, BV_TRAY_ACTIVATE for a click on the icon, 0 on timeout. */
#define BV_TRAY_ACTIVATE 0x7fffffff
int32_t bv_shell_tray_poll(uint32_t timeout_ms);
int32_t bv_shell_tray_close(void);
int32_t bv_shell_autostart(int32_t action); /* 0 query, 1 enable, 2 disable; returns 0 or 1 */
/* System service, for the login screen. 0 query; returns 0 absent, 1 installed, 2 running.
 * Installing always goes through the OS's own approval prompt. 1 install, 2 remove. */
int32_t bv_shell_service(int32_t action);
/* A private per-user folder (created 0700 or user-only ACL). For a service: its own. */
int32_t bv_shell_data_dir(uint8_t *buf, size_t cap);

#ifdef __cplusplus
}
#endif
#endif

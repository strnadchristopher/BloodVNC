/* The viewer window on Linux, X11 and Wayland: SDL3 for the window and input, EGL/GLES to draw.
 * Hardware frames are imported as DMA-BUFs, so decoded pixels never pass through the CPU. */
#include "bv_codec.h"
#include "bv_linux.h"
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <SDL3/SDL.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define API __attribute__((visibility("default")))
#define GLFN(X) X(PFNGLCREATESHADERPROC, CreateShader) X(PFNGLSHADERSOURCEPROC, ShaderSource) X(PFNGLCOMPILESHADERPROC, CompileShader) \
  X(PFNGLCREATEPROGRAMPROC, CreateProgram) X(PFNGLATTACHSHADERPROC, AttachShader) X(PFNGLLINKPROGRAMPROC, LinkProgram) \
  X(PFNGLGETPROGRAMIVPROC, GetProgramiv) X(PFNGLUSEPROGRAMPROC, UseProgram) X(PFNGLGETUNIFORMLOCATIONPROC, GetUniformLocation) \
  X(PFNGLUNIFORM1IPROC, Uniform1i) X(PFNGLUNIFORM4FPROC, Uniform4f) X(PFNGLBINDATTRIBLOCATIONPROC, BindAttribLocation) \
  X(PFNGLVERTEXATTRIBPOINTERPROC, VertexAttribPointer) X(PFNGLENABLEVERTEXATTRIBARRAYPROC, EnableVertexAttribArray) \
  X(PFNGLGENTEXTURESPROC, GenTextures) X(PFNGLBINDTEXTUREPROC, BindTexture) X(PFNGLACTIVETEXTUREPROC, ActiveTexture) \
  X(PFNGLTEXPARAMETERIPROC, TexParameteri) X(PFNGLTEXIMAGE2DPROC, TexImage2D) X(PFNGLTEXSUBIMAGE2DPROC, TexSubImage2D) \
  X(PFNGLPIXELSTOREIPROC, PixelStorei) X(PFNGLVIEWPORTPROC, Viewport) X(PFNGLCLEARCOLORPROC, ClearColor) X(PFNGLCLEARPROC, Clear) \
  X(PFNGLDRAWARRAYSPROC, DrawArrays) X(PFNGLENABLEPROC, Enable) X(PFNGLDISABLEPROC, Disable) X(PFNGLBLENDFUNCPROC, BlendFunc) X(PFNGLGETERRORPROC, GetError)
#define DECL(t, n) static t gl##n##_;
GLFN(DECL)
static PFNEGLCREATEIMAGEKHRPROC mk_image; static PFNEGLDESTROYIMAGEKHRPROC rm_image; static PFNGLEGLIMAGETARGETTEXTURE2DOESPROC tex_image;

static struct {
  uint64_t id;
  SDL_Window *win; SDL_GLContext gl; uint32_t wake;
  pthread_mutex_t lock;        /* GL context, decoder and everything drawn */
  bvc_decoder *dec; int codec;
  GLuint yuv, rgb, tex[5];     /* y, u or uv, v, overlay, the host's pointer */
  GLint u_mode, u_range; int tw[3], th[3];
  int have, hw, no_dmabuf, full, vw, vh, ww, wh; /* video and window size in pixels */
  int ox, oy, ow, oh;          /* overlay */
  uint8_t *cur_px; bv_cursor cur; int cur_new; SDL_Cursor *sdl_cur, *arrow; int cur_hidden; /* cur_*: under qlock */
  pthread_mutex_t qlock;
  bv_view_stats st;
  bv_event q[256]; int qn;
  int in_overlay, focused, grab, scale, locks; /* locks: what the host was last told, -1 nothing yet */ uint8_t down[232], btn; float wheel_x, wheel_y; /* down, btn: what the host thinks is held */
  atomic_int capture; atomic_uint polls; int guarded, hush; /* hush: just released from a game that may still hold the host's pointer */
  bv_cursor at; int cw, ch;    /* the host's pointer, drawn while captured; under lock */
  int moved; uint64_t drawn;   /* `at` has yet to be shown; when anything was last drawn; under lock */
} V = { .lock = PTHREAD_MUTEX_INITIALIZER, .qlock = PTHREAD_MUTEX_INITIALIZER };

static const char VS[] = "attribute vec2 p;varying vec2 t;uniform vec4 box;void main(){t=p;gl_Position=vec4(box.xy+p*box.zw,0.,1.);}";
static const char FS_YUV[] =
  "precision highp float;varying vec2 t;uniform sampler2D a,b,c;uniform int mode,range;void main(){"
  "float y=texture2D(a,t).r;vec2 q=mode==1?texture2D(b,t).rg:vec2(texture2D(b,t).r,texture2D(c,t).r);"
  "if(range==0){y=(y-0.0627451)*1.1643836;q=(q-0.5019608)*1.1383929;}else q-=0.5019608;"
  "gl_FragColor=vec4(y+1.5748*q.y,y-0.187324*q.x-0.468124*q.y,y+1.8556*q.x,1.);}";
static const char FS_RGB[] = "precision mediump float;varying vec2 t;uniform sampler2D a;void main(){gl_FragColor=texture2D(a,t).bgra;}";

static GLuint program(const char *fs) {
  GLuint p = glCreateProgram_(); const char *src[] = { VS, fs };
  for (int i = 0; i < 2; i++) { GLuint s = glCreateShader_(i ? GL_FRAGMENT_SHADER : GL_VERTEX_SHADER); glShaderSource_(s, 1, &src[i], NULL); glCompileShader_(s); glAttachShader_(p, s); }
  glBindAttribLocation_(p, 0, "p"); glLinkProgram_(p);
  GLint ok = 0; glGetProgramiv_(p, GL_LINK_STATUS, &ok);
  return ok ? p : 0;
}

/* The video's place in the window: whole picture, centred, never stretched. */
static void fit(int *x, int *y, int *w, int *h) {
  *w = V.ww; *h = V.wh; *x = *y = 0;
  if (!V.vw || !V.vh || !V.ww || !V.wh) return;
  if (abs(V.vw - V.ww) <= 1 && abs(V.vh - V.wh) <= 1) return; /* odd window, even video */
  if ((int64_t)V.ww * V.vh > (int64_t)V.wh * V.vw) *w = (int)((int64_t)V.wh * V.vw / V.vh); else *h = (int)((int64_t)V.ww * V.vh / V.vw);
  *x = (V.ww - *w) / 2; *y = (V.wh - *h) / 2;
}

static void box(GLuint prog, int x, int y, int w, int h) {
  glUniform4f_(glGetUniformLocation_(prog, "box"), 2.f * x / V.ww - 1, 1 - 2.f * y / V.wh, 2.f * w / V.ww, -2.f * h / V.wh);
}
/* `lock` held and the context current. */
static void draw(void) {
  int x, y, w, h;
  if (!V.ww || !V.wh) return;
  glViewport_(0, 0, V.ww, V.wh); glClearColor_(0, 0, 0, 1); glClear_(GL_COLOR_BUFFER_BIT);
  if (V.have) {
    fit(&x, &y, &w, &h);
    GLint f = w == V.vw && h == V.vh ? GL_NEAREST : GL_LINEAR;
    glUseProgram_(V.yuv);
    for (int i = 0; i < 3; i++) {
      glActiveTexture_(GL_TEXTURE0 + i); glBindTexture_(GL_TEXTURE_2D, V.tex[i]);
      GLint g = i ? GL_LINEAR : f; /* chroma is half size, so it's always interpolated */
      glTexParameteri_(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, g); glTexParameteri_(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, g);
    }
    glUniform1i_(V.u_mode, V.hw); glUniform1i_(V.u_range, V.full);
    box(V.yuv, x, y, w, h); glDrawArrays_(GL_TRIANGLE_STRIP, 0, 4);
  }
  if (V.ow) {
    glUseProgram_(V.rgb); glActiveTexture_(GL_TEXTURE0); glBindTexture_(GL_TEXTURE_2D, V.tex[3]);
    glEnable_(GL_BLEND); glBlendFunc_(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    box(V.rgb, V.ox, V.oy, V.ow, V.oh); glDrawArrays_(GL_TRIANGLE_STRIP, 0, 4); glDisable_(GL_BLEND);
  }
  if (atomic_load(&V.capture) && V.at.visible && V.cw && V.have) {
    fit(&x, &y, &w, &h); float k = (float)w / (float)V.vw;
    glUseProgram_(V.rgb); glActiveTexture_(GL_TEXTURE0); glBindTexture_(GL_TEXTURE_2D, V.tex[4]);
    glEnable_(GL_BLEND); glBlendFunc_(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    box(V.rgb, x + (int)((int64_t)V.at.x * (w - 1) / 65535) - (int)(V.at.hot_x * k + 0.5f), y + (int)((int64_t)V.at.y * (h - 1) / 65535) - (int)(V.at.hot_y * k + 0.5f), (int)(V.cw * k + 0.5f), (int)(V.ch * k + 0.5f));
    glDrawArrays_(GL_TRIANGLE_STRIP, 0, 4); glDisable_(GL_BLEND);
  }
  SDL_GL_SwapWindow(V.win);
  V.moved = 0; V.drawn = bv_now();
}

static int show_dmabuf(const bvc_frame *f) {
  if (V.no_dmabuf || !f->hw || f->dma.planes != 2) return 0;
  EGLDisplay d = (EGLDisplay)SDL_EGL_GetCurrentDisplay();
  for (int i = 0; i < 2; i++) {
    EGLint a[] = { EGL_WIDTH, i ? (f->width + 1) / 2 : f->width, EGL_HEIGHT, i ? (f->height + 1) / 2 : f->height,
      EGL_LINUX_DRM_FOURCC_EXT, i ? 0x38385247 /* GR88 */ : 0x20203852 /* R8 */, EGL_DMA_BUF_PLANE0_FD_EXT, f->dma.fd[i],
      EGL_DMA_BUF_PLANE0_OFFSET_EXT, (EGLint)f->dma.offset[i], EGL_DMA_BUF_PLANE0_PITCH_EXT, (EGLint)f->dma.stride[i],
      EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT, (EGLint)(f->dma.modifier & 0xffffffff), EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT, (EGLint)(f->dma.modifier >> 32), EGL_NONE };
    if (f->dma.modifier == 0x00ffffffffffffffull) a[12] = EGL_NONE;
    EGLImageKHR im = mk_image(d, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, NULL, a);
    if (im == EGL_NO_IMAGE_KHR) { V.no_dmabuf = 1; return 0; }
    glActiveTexture_(GL_TEXTURE0 + i); glBindTexture_(GL_TEXTURE_2D, V.tex[i]);
    while (glGetError_() != GL_NO_ERROR) {}
    tex_image(GL_TEXTURE_2D, (GLeglImageOES)im); rm_image(d, im);
    if (glGetError_() != GL_NO_ERROR) { V.no_dmabuf = 1; return 0; }
    V.tw[i] = 0; /* no longer a texture we can update in place */
  }
  return 1;
}
static void show_planes(const bvc_frame *f) {
  for (int i = 0; i < 3; i++) {
    int w = i ? (f->width + 1) / 2 : f->width, h = i ? (f->height + 1) / 2 : f->height;
    glActiveTexture_(GL_TEXTURE0 + i); glBindTexture_(GL_TEXTURE_2D, V.tex[i]);
    glPixelStorei_(GL_UNPACK_ALIGNMENT, 1); glPixelStorei_(GL_UNPACK_ROW_LENGTH_EXT, f->stride[i]);
    if (V.tw[i] != w || V.th[i] != h) { glTexImage2D_(GL_TEXTURE_2D, 0, GL_LUMINANCE, w, h, 0, GL_LUMINANCE, GL_UNSIGNED_BYTE, f->plane[i]); V.tw[i] = w; V.th[i] = h; }
    else glTexSubImage2D_(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_LUMINANCE, GL_UNSIGNED_BYTE, f->plane[i]);
  }
  glPixelStorei_(GL_UNPACK_ROW_LENGTH_EXT, 0);
}

static int current(int on) { return SDL_GL_MakeCurrent(V.win, on ? V.gl : NULL); }
static void wake(void) { SDL_Event e = { .type = V.wake }; SDL_PushEvent(&e); }

/* AV1 is only offered where the GPU decoded a test picture, and no longer once it keeps failing on real ones. */
static atomic_int av1 = -1, av1_allowed; static int av1_fails;
API void bv_view_allow_av1(int32_t on) { atomic_store(&av1_allowed, on == 1); }
API int32_t bv_view_codecs(void) {
  int a = atomic_load(&av1_allowed) ? atomic_load(&av1) : 0;
  if (a < 0) { a = bvc_dec_av1(NULL); atomic_store(&av1, a); }
  return BV_CODEC_H264 | BV_CODEC_HEVC | (a ? BV_CODEC_AV1 : 0);
}

API int32_t bv_view_open(const bv_view_config *cfg, const uint8_t *title, size_t len, uint64_t *view) {
  if (V.win) return bv_set_error(BV_E_FAIL, "one window per process");
  if (cfg->codec && !(cfg->codec & (BV_CODEC_H264 | BV_CODEC_HEVC | BV_CODEC_AV1))) return bv_set_error(BV_E_UNSUPPORTED, "unknown video format");
  char t[256]; size_t n = len < 255 ? len : 255; memcpy(t, title, n); t[n] = 0;
  SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "wayland,x11"); SDL_SetHint(SDL_HINT_APP_ID, "bloodvnc"); SDL_SetHint(SDL_HINT_APP_NAME, "BloodVNC");
  SDL_SetHint(SDL_HINT_VIDEO_WAYLAND_SCALE_TO_DISPLAY, "0"); SDL_SetHint(SDL_HINT_MOUSE_FOCUS_CLICKTHROUGH, "1");
  SDL_SetHint(SDL_HINT_NO_SIGNAL_HANDLERS, "1"); SDL_SetHint(SDL_HINT_OPENGL_ES_DRIVER, "1");
  if (!SDL_Init(SDL_INIT_VIDEO)) return bv_set_error(BV_E_FAIL, "no display: %s", SDL_GetError());
  SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES); SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 2);
  SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 0);
  float s = SDL_GetDisplayContentScale(SDL_GetPrimaryDisplay()); if (s < 0.5f) s = 1;
  int w = cfg->width ? (int)cfg->width : 1280, h = cfg->height ? (int)cfg->height : 720;
  SDL_WindowFlags f = SDL_WINDOW_OPENGL | SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY;
  if (cfg->flags & BV_VIEW_FULLSCREEN) f |= SDL_WINDOW_FULLSCREEN;
  if (cfg->flags & BV_VIEW_HIDDEN) f |= SDL_WINDOW_HIDDEN;
  V.win = SDL_CreateWindow(t, w, h, f);
  if (!V.win || !(V.gl = SDL_GL_CreateContext(V.win))) {
    bv_set_error(BV_E_FAIL, "can't open a window: %s", SDL_GetError());
    if (V.win) SDL_DestroyWindow(V.win);
    V.win = NULL; SDL_Quit(); return BV_E_FAIL;
  }
  /* Sizes are pixels in the ABI and logical units in SDL. */
  float d = SDL_GetWindowPixelDensity(V.win);
  if (d > 1.01f && !(cfg->flags & BV_VIEW_FULLSCREEN)) SDL_SetWindowSize(V.win, (int)(w / d + 0.5f), (int)(h / d + 0.5f));
#define LOAD(ty, nm) gl##nm##_ = (ty)SDL_GL_GetProcAddress("gl" #nm);
  GLFN(LOAD)
  mk_image = (PFNEGLCREATEIMAGEKHRPROC)SDL_EGL_GetProcAddress("eglCreateImageKHR"); rm_image = (PFNEGLDESTROYIMAGEKHRPROC)SDL_EGL_GetProcAddress("eglDestroyImageKHR");
  tex_image = (PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)SDL_EGL_GetProcAddress("glEGLImageTargetTexture2DOES");
  V.no_dmabuf = !mk_image || !rm_image || !tex_image || !SDL_GL_ExtensionSupported("GL_OES_EGL_image");
  SDL_GL_SetSwapInterval(0);
  V.yuv = program(FS_YUV); V.rgb = program(FS_RGB);
  if (!V.yuv || !V.rgb) { V.id = 1; bv_view_close(1); return bv_set_error(BV_E_FAIL, "the graphics driver rejected the shaders"); }
  static const GLfloat quad[] = { 0, 0, 1, 0, 0, 1, 1, 1 };
  glVertexAttribPointer_(0, 2, GL_FLOAT, GL_FALSE, 0, quad); glEnableVertexAttribArray_(0);
  glGenTextures_(5, V.tex);
  for (int i = 0; i < 5; i++) {
    glBindTexture_(GL_TEXTURE_2D, V.tex[i]);
    glTexParameteri_(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE); glTexParameteri_(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexParameteri_(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST); glTexParameteri_(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
  }
  glUseProgram_(V.yuv);
  static const char *const names[] = { "a", "b", "c" };
  for (int i = 0; i < 3; i++) glUniform1i_(glGetUniformLocation_(V.yuv, names[i]), i);
  V.u_mode = glGetUniformLocation_(V.yuv, "mode"); V.u_range = glGetUniformLocation_(V.yuv, "range");
  glUseProgram_(V.rgb); glUniform1i_(glGetUniformLocation_(V.rgb, "a"), 0);
  V.codec = (int)cfg->codec; V.wake = SDL_RegisterEvents(1); V.arrow = SDL_GetDefaultCursor();
  SDL_GetWindowSizeInPixels(V.win, &V.ww, &V.wh);
  V.qn = 0; V.id++; if (!V.id) V.id = 1;
  draw(); current(0);
  bv_view_set(V.id, cfg->flags);
  *view = V.id;
  return 0;
}

static int live(uint64_t v) { return V.win && v == V.id; }
#define NEED(v) if (!live(v)) return bv_set_error(BV_E_GONE, "the window is closed")

API int32_t bv_view_submit(uint64_t v, const bv_frame *info, const uint8_t *data, size_t len) {
  uint64_t t0 = bv_now(); bvc_frame f; int32_t r = 0;
  pthread_mutex_lock(&V.lock);
  if (!live(v)) { pthread_mutex_unlock(&V.lock); return bv_set_error(BV_E_GONE, "the window is closed"); }
  if (info->codec != BV_CODEC_H264 && !(bv_view_codecs() & (int)info->codec)) { pthread_mutex_unlock(&V.lock); return bv_set_error(BV_E_UNSUPPORTED, "this machine doesn't decode that video format"); }
  if (!V.dec || V.codec != (int)info->codec) {
    char err[200] = "";
    bvc_dec_close(V.dec); V.codec = (int)info->codec;
    V.dec = bvc_dec_open(V.codec == BV_CODEC_AV1 ? BVC_AV1 : V.codec == BV_CODEC_HEVC ? BVC_HEVC : BVC_H264, BVC_AUTO, NULL, err, sizeof err);
    if (!V.dec) { pthread_mutex_unlock(&V.lock); return bv_set_error(BV_E_UNSUPPORTED, "%s", err); }
  }
  bvc_dec_expect(V.dec, info->width, info->height);
  int got = bvc_dec_packet(V.dec, data, len, (int64_t)info->id, &f);
  V.st.decode_ns = bv_now() - t0;
  if (info->codec == BV_CODEC_AV1) {
    if (got > 0) av1_fails = 0;
    else if (info->flags & BV_FRAME_KEY && ++av1_fails == 3) atomic_store(&av1, 0); /* the core then asks for HEVC or H.264 */
  }
  if (got < 0) { V.st.dropped++; r = BV_E_AGAIN; }
  else if (got > 0 && current(1)) {
    int hw = show_dmabuf(&f);
    if (hw || bvc_dec_download(V.dec, &f) == 0) {
      if (!hw) show_planes(&f);
      V.hw = hw; V.full = f.full_range; V.vw = f.width; V.vh = f.height; V.have = 1;
      draw();
      V.st.last_id = info->id; V.st.presented_at_ns = bv_now(); V.st.present_ns = V.st.presented_at_ns - t0; V.st.hardware = (uint32_t)bvc_dec_is_hw(V.dec);
    }
    current(0);
  }
  pthread_mutex_unlock(&V.lock);
  return r;
}

static void redraw(void) { pthread_mutex_lock(&V.lock); if (current(1)) { draw(); current(0); } pthread_mutex_unlock(&V.lock); }
static void push(bv_event e) {
  bv_event *l = V.qn ? &V.q[V.qn - 1] : NULL;
  if (l && l->type == e.type && ((e.type == BV_EV_INPUT && e.input.type == BV_IN_MOVE && l->input.type == BV_IN_MOVE) || e.type == BV_EV_RESIZE)) { *l = e; return; }
  if (l && l->type == BV_EV_INPUT && e.type == BV_EV_INPUT && e.input.type == BV_IN_REL_MOVE && l->input.type == BV_IN_REL_MOVE &&
      abs(l->input.x) < 1 << 29 && abs(l->input.y) < 1 << 29) { l->input.x += e.input.x; l->input.y += e.input.y; return; } /* every step counts */
  if (V.qn < 256) V.q[V.qn++] = e;
}
static void input(uint32_t type, uint32_t code, int x, int y, int value) {
  uint32_t flags = (type == BV_IN_BUTTON || type == BV_IN_SCROLL) && atomic_load(&V.capture) ? BV_IN_NO_POS : 0;
  push((bv_event){ .type = BV_EV_INPUT, .input = { .type = type, .code = code, .x = x, .y = y, .value = value, .flags = flags } });
}
/* Later releases of these keys are then swallowed, because the host no longer has them down. */
static void release_all(void) { input(BV_IN_RELEASE_ALL, 0, 0, 0, 0); memset(V.down, 0, sizeof V.down); V.btn = 0; V.locks = -1; }
static int locks_now(void) { SDL_Keymod m = SDL_GetModState(); return (m & SDL_KMOD_CAPS ? BV_LOCK_CAPS : 0) | (m & SDL_KMOD_NUM ? BV_LOCK_NUM : 0); }
static void tell_locks(void) { V.locks = locks_now(); input(BV_IN_LOCKS, (uint32_t)V.locks, 0, 0, BV_LOCK_CAPS | BV_LOCK_NUM); }
static int is_lock(SDL_Scancode s) { return s == SDL_SCANCODE_CAPSLOCK || s == SDL_SCANCODE_NUMLOCKCLEAR; }
static void button(uint32_t b, int down, int x, int y) {
  uint8_t bit = (uint8_t)(1 << b);
  if (b < 1 || b > 5 || (!down && !(V.btn & bit))) return;
  V.btn = (uint8_t)(down ? V.btn | bit : V.btn & ~bit); input(BV_IN_BUTTON, b, x, y, down);
}

/* Window units to window pixels, and to 0..65535 over the video. */
static void spot(float x, float y, int *px, int *py, int *vx, int *vy) {
  float d = SDL_GetWindowPixelDensity(V.win); int bx, by, bw, bh;
  *px = (int)(x * d); *py = (int)(y * d); fit(&bx, &by, &bw, &bh);
  int a = *px - bx, b = *py - by;
  a = a < 0 ? 0 : a >= bw ? bw - 1 : a; b = b < 0 ? 0 : b >= bh ? bh - 1 : b;
  *vx = bw > 1 ? (int)(((int64_t)a * 65535 + (bw - 1) / 2) / (bw - 1)) : 0; *vy = bh > 1 ? (int)(((int64_t)b * 65535 + (bh - 1) / 2) / (bh - 1)) : 0;
}
static void show_cursor(void) {
  if (V.in_overlay) { SDL_SetCursor(V.arrow); SDL_ShowCursor(); return; }
  if (V.sdl_cur) SDL_SetCursor(V.sdl_cur);
  if (V.cur_hidden) SDL_HideCursor(); else SDL_ShowCursor();
}
static void take_cursor(void) {
  pthread_mutex_lock(&V.qlock);
  if (V.cur_new) {
    if (V.cur_px) {
      SDL_Surface *s = SDL_CreateSurfaceFrom((int)V.cur.width, (int)V.cur.height, SDL_PIXELFORMAT_BGRA32, V.cur_px, (int)V.cur.width * 4);
      SDL_Cursor *c = s ? SDL_CreateColorCursor(s, (int)V.cur.hot_x, (int)V.cur.hot_y) : NULL;
      SDL_DestroySurface(s);
      if (c) { SDL_SetCursor(c); if (V.sdl_cur) SDL_DestroyCursor(V.sdl_cur); V.sdl_cur = c; }
      free(V.cur_px); V.cur_px = NULL;
    }
    V.cur_hidden = !V.cur.visible; V.cur_new = 0; show_cursor();
  }
  pthread_mutex_unlock(&V.qlock);
}
/* While captured, the host's pointer is part of the picture. It goes along with the next one while video is flowing, and
 * gets a drawing of its own only when no picture comes: a busy mouse would hold up the video. Returns ms until then, or `ms`. */
static int pointer_due(int ms) {
  pthread_mutex_lock(&V.lock);
  uint64_t a = V.st.presented_at_ns + 25000000, b = V.drawn + 8000000, at = a > b ? a : b, now = bv_now();
  int wait = !V.moved || !atomic_load(&V.capture) ? ms : at > now ? (int)((at - now + 999999) / 1000000) : 0;
  pthread_mutex_unlock(&V.lock);
  if (!wait && ms) { redraw(); return ms; }
  return ms < 0 || wait < ms ? wait : ms;
}

/* ---- pointer capture ---- */
/* The last way out. Everything else that releases the pointer runs on the window's thread, so if that thread hangs while the
 * pointer is locked, end the process: the display server then frees pointer and keyboard, and the host releases every key. */
static void *guard(void *arg) {
  unsigned seen = 0; int still = 0;
  for (;;) {
    usleep(500000); /* counts wake-ups, not time, so waking from sleep doesn't look like a hang */
    unsigned now = atomic_load(&V.polls);
    still = atomic_load(&V.capture) && now == seen ? still + 1 : 0; seen = now;
    if (still < 6) continue;
    static const char why[] = "The viewer stopped responding while it held the mouse, so it closed to free it.\n";
    if (write(2, why, sizeof why - 1) < 0) {}
    _exit(70);
  }
  return arg;
}
static void capture_end(int why) {
  if (!atomic_exchange(&V.capture, 0)) return;
  SDL_SetWindowRelativeMouseMode(V.win, false);
  /* Where the host's pointer is, or the middle. SDL alone would leave it wherever the movement added up to. */
  int x, y, w, h; float d = SDL_GetWindowPixelDensity(V.win);
  pthread_mutex_lock(&V.lock); fit(&x, &y, &w, &h); bv_cursor at = V.at; pthread_mutex_unlock(&V.lock);
  if (!at.visible) at.x = at.y = 32768;
  SDL_WarpMouseInWindow(V.win, (x + (float)at.x * (w - 1) / 65535) / d, (y + (float)at.y * (h - 1) / 65535) / d);
  V.hush = !at.visible; release_all(); show_cursor(); redraw();
  push((bv_event){ .type = BV_EV_CAPTURE, .b = why });
}
static int32_t capture_start(void) {
  if (atomic_load(&V.capture)) return 0;
  if (!(SDL_GetWindowFlags(V.win) & SDL_WINDOW_INPUT_FOCUS)) return bv_set_error(BV_E_AGAIN, "the window isn't in front");
  if (!V.guarded) {
    pthread_t t;
    if (pthread_create(&t, NULL, guard, NULL)) return bv_set_error(BV_E_FAIL, "can't watch over the mouse capture");
    pthread_detach(t); V.guarded = 1;
  }
  if (!SDL_SetWindowRelativeMouseMode(V.win, true)) return bv_set_error(BV_E_UNSUPPORTED, "this desktop can't lock the mouse: %s", SDL_GetError());
  V.in_overlay = V.hush = 0; atomic_store(&V.capture, 1);
  redraw(); push((bv_event){ .type = BV_EV_CAPTURE, .a = 1 });
  return 0;
}

static int is_hotkey(const SDL_KeyboardEvent *k) {
  if (!(k->mod & SDL_KMOD_CTRL) || !(k->mod & SDL_KMOD_ALT) || !(k->mod & SDL_KMOD_SHIFT) || k->mod & SDL_KMOD_GUI) return 0;
  /* the key in the US position, or the one that types the letter here */
  static const struct { SDL_Scancode s; SDL_Keycode k; } keys[] = { { SDL_SCANCODE_B, SDLK_B }, { SDL_SCANCODE_F, SDLK_F }, { SDL_SCANCODE_Q, SDLK_Q }, { SDL_SCANCODE_Z, SDLK_Z } };
  for (int i = 0; i < 4; i++) if (k->key == keys[i].k) return i + 1;
  for (int i = 0; i < 4; i++) if (k->scancode == keys[i].s) return i + 1;
  return 0;
}

static void on_event(const SDL_Event *e) {
  int px, py, vx, vy;
  switch (e->type) {
  case SDL_EVENT_QUIT: case SDL_EVENT_WINDOW_CLOSE_REQUESTED: push((bv_event){ .type = BV_EV_CLOSE }); break;
  case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED: case SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED:
    pthread_mutex_lock(&V.lock); SDL_GetWindowSizeInPixels(V.win, &V.ww, &V.wh); pthread_mutex_unlock(&V.lock);
    redraw();
    push((bv_event){ .type = BV_EV_RESIZE, .a = V.ww, .b = V.wh, .c = (int)(SDL_GetWindowDisplayScale(V.win) * 1000 + 0.5f) });
    break;
  case SDL_EVENT_WINDOW_EXPOSED: redraw(); break;
  case SDL_EVENT_WINDOW_ENTER_FULLSCREEN: case SDL_EVENT_WINDOW_LEAVE_FULLSCREEN: push((bv_event){ .type = BV_EV_FULLSCREEN, .a = e->type == SDL_EVENT_WINDOW_ENTER_FULLSCREEN }); break;
  case SDL_EVENT_WINDOW_FOCUS_GAINED: case SDL_EVENT_WINDOW_FOCUS_LOST:
    V.focused = e->type == SDL_EVENT_WINDOW_FOCUS_GAINED;
    V.locks = -1;
    if (!V.focused) { capture_end(2); release_all(); }
    push((bv_event){ .type = BV_EV_FOCUS, .a = V.focused });
    break;
  case SDL_EVENT_KEY_DOWN: case SDL_EVENT_KEY_UP: {
    int h = is_hotkey(&e->key);
    if (h && (e->key.down || !(e->key.scancode < 232 && V.down[e->key.scancode]))) {
      if (!e->key.down || e->key.repeat) break;
      int had = atomic_load(&V.capture);
      if (had && h != 2) capture_end(1); else release_all(); /* only full screen leaves the mouse captured */
      if (h != 4 || !had) push((bv_event){ .type = BV_EV_HOTKEY, .a = h });
      break;
    }
    if (e->key.scancode < 4 || e->key.scancode > 231) break; /* SDL scancodes are USB HID usages in this range */
    if (e->key.repeat || !e->key.down) { if (!V.down[e->key.scancode]) break; }
    V.down[e->key.scancode] = e->key.down;
    if (e->key.down && !e->key.repeat && !is_lock(e->key.scancode)) tell_locks();
    input(BV_IN_KEY, (uint32_t)e->key.scancode, 0, 0, e->key.repeat ? 2 : e->key.down);
    break;
  }
  case SDL_EVENT_MOUSE_MOTION: {
    if (atomic_load(&V.capture)) { input(BV_IN_REL_MOVE, 0, (int)(e->motion.xrel * 65536), (int)(e->motion.yrel * 65536), 0); break; }
    spot(e->motion.x, e->motion.y, &px, &py, &vx, &vy);
    pthread_mutex_lock(&V.lock); if (V.at.visible) V.hush = 0; int in = V.ow && px >= V.ox && py >= V.oy && px < V.ox + V.ow && py < V.oy + V.oh, ox = V.ox, oy = V.oy; pthread_mutex_unlock(&V.lock);
    if (e->motion.state && !V.in_overlay) in = 0; /* a drag that started on the video stays there */
    if (in != V.in_overlay) { V.in_overlay = in; show_cursor(); if (!in) push((bv_event){ .type = BV_EV_OVERLAY, .c = 3 }); }
    if (in) push((bv_event){ .type = BV_EV_OVERLAY, .a = px - ox, .b = py - oy, .c = 0 });
    else if (!V.hush) input(BV_IN_MOVE, 0, vx, vy, 0); /* a position would jerk the view of a game that holds the pointer */
    break;
  }
  case SDL_EVENT_MOUSE_BUTTON_DOWN: case SDL_EVENT_MOUSE_BUTTON_UP: {
    if (atomic_load(&V.capture)) { button(e->button.button, e->button.down, 0, 0); break; }
    spot(e->button.x, e->button.y, &px, &py, &vx, &vy);
    if (V.in_overlay) { if (e->button.button == 1) push((bv_event){ .type = BV_EV_OVERLAY, .a = px - V.ox, .b = py - V.oy, .c = e->button.down ? 1 : 2 }); break; }
    if (e->button.down) V.hush = 0;
    button(e->button.button, e->button.down, vx, vy);
    break;
  }
  case SDL_EVENT_MOUSE_WHEEL: {
    V.wheel_x += e->wheel.x * 120; V.wheel_y -= e->wheel.y * 120;
    int x = (int)V.wheel_x, y = (int)V.wheel_y; V.wheel_x -= (float)x; V.wheel_y -= (float)y;
    if (!V.in_overlay && (x || y)) input(BV_IN_SCROLL, 0, x, y, 0);
    break;
  }
  default: break;
  }
}

API int32_t bv_view_poll(uint64_t v, uint32_t ms, bv_event *out, size_t max) {
  NEED(v);
  atomic_fetch_add(&V.polls, 1);
  SDL_Event e;
  if (!V.qn && SDL_WaitEventTimeout(&e, pointer_due(ms > 0x7fffffff ? -1 : (int)ms))) {
    do { if (e.type == V.wake) take_cursor(); else on_event(&e); } while (V.qn < 250 && SDL_PollEvent(&e));
  }
  /* A Wayland desktop says which locks are on only after giving the window the keyboard. */
  if (V.focused && !V.down[SDL_SCANCODE_CAPSLOCK] && !V.down[SDL_SCANCODE_NUMLOCKCLEAR] && V.locks != locks_now()) tell_locks();
  int n = V.qn < (int)max ? V.qn : (int)max;
  memcpy(out, V.q, (size_t)n * sizeof *out);
  memmove(V.q, V.q + n, (size_t)(V.qn - n) * sizeof *out); V.qn -= n;
  return n;
}
API int32_t bv_view_set(uint64_t v, uint32_t flags) {
  NEED(v);
  SDL_SetWindowFullscreen(V.win, (flags & BV_VIEW_FULLSCREEN) != 0);
  SDL_SetWindowKeyboardGrab(V.win, (flags & BV_VIEW_GRAB_KEYS) != 0);
  if (flags & BV_VIEW_HIDDEN) SDL_HideWindow(V.win); else SDL_ShowWindow(V.win);
  if (flags & BV_VIEW_CAPTURE && !(flags & BV_VIEW_HIDDEN)) return capture_start();
  capture_end(4);
  return 0;
}
API int32_t bv_view_title(uint64_t v, const uint8_t *title, size_t len) {
  NEED(v);
  char t[256]; size_t n = len < 255 ? len : 255; memcpy(t, title, n); t[n] = 0;
  return SDL_SetWindowTitle(V.win, t) ? 0 : BV_E_FAIL;
}
API int32_t bv_view_cursor(uint64_t v, const bv_cursor *info, const uint8_t *px, size_t len) {
  NEED(v);
  size_t need = (size_t)info->width * info->height * 4; uint8_t *c = NULL;
  if (px && len) {
    if (!info->width || info->width > 512 || info->height > 512 || len < need || info->hot_x >= info->width || info->hot_y >= info->height) return BV_E_INVALID;
    if (!(c = malloc(need))) return BV_E_FAIL;
    /* SDL wants straight alpha */
    for (size_t i = 0; i < need; i += 4) { unsigned a = px[i + 3]; for (int k = 0; k < 3; k++) { unsigned q = a ? (px[i + k] * 255u + a / 2) / a : 0; c[i + k] = (uint8_t)(q > 255 ? 255 : q); } c[i + 3] = (uint8_t)a; }
  }
  pthread_mutex_lock(&V.lock); /* the same pointer as a picture, for while the mouse is captured */
  if (live(v)) {
    if (c && current(1)) {
      glActiveTexture_(GL_TEXTURE0); glBindTexture_(GL_TEXTURE_2D, V.tex[4]); glPixelStorei_(GL_UNPACK_ALIGNMENT, 4);
      glTexImage2D_(GL_TEXTURE_2D, 0, GL_RGBA, (int)info->width, (int)info->height, 0, GL_RGBA, GL_UNSIGNED_BYTE, px); current(0);
      V.at = *info; V.cw = (int)info->width; V.ch = (int)info->height;
    }
    V.at.x = info->x; V.at.y = info->y; V.at.visible = info->visible; V.moved = 1;
  }
  pthread_mutex_unlock(&V.lock);
  pthread_mutex_lock(&V.qlock);
  if (c) { free(V.cur_px); V.cur_px = c; V.cur = *info; } else V.cur.visible = info->visible;
  int first = !V.cur_new; V.cur_new = 1;
  pthread_mutex_unlock(&V.qlock);
  if (first) wake();
  return 0;
}
API int32_t bv_view_overlay(uint64_t v, int32_t x, int32_t y, uint32_t w, uint32_t h, const uint8_t *px, size_t len) {
  if (w && (w > 8192 || h > 8192 || !h || len < (size_t)w * h * 4)) return BV_E_INVALID;
  pthread_mutex_lock(&V.lock);
  int ok = live(v) && current(1);
  if (ok) {
    if (w) { glActiveTexture_(GL_TEXTURE0); glBindTexture_(GL_TEXTURE_2D, V.tex[3]); glPixelStorei_(GL_UNPACK_ALIGNMENT, 4); glTexImage2D_(GL_TEXTURE_2D, 0, GL_RGBA, (int)w, (int)h, 0, GL_RGBA, GL_UNSIGNED_BYTE, px); }
    V.ox = x; V.oy = y; V.ow = (int)w; V.oh = w ? (int)h : 0;
    draw(); current(0);
  }
  pthread_mutex_unlock(&V.lock);
  return ok ? 0 : bv_set_error(BV_E_GONE, "the window is closed");
}
API int32_t bv_view_get_stats(uint64_t v, bv_view_stats *out) {
  pthread_mutex_lock(&V.lock); *out = V.st; int ok = live(v); pthread_mutex_unlock(&V.lock);
  return ok ? 0 : BV_E_GONE;
}
API int32_t bv_view_close(uint64_t v) {
  NEED(v);
  capture_end(4);
  pthread_mutex_lock(&V.lock);
  current(0); SDL_GL_DestroyContext(V.gl); bvc_dec_close(V.dec); V.dec = NULL;
  if (V.sdl_cur) SDL_DestroyCursor(V.sdl_cur);
  V.sdl_cur = NULL; SDL_DestroyWindow(V.win); V.win = NULL; V.have = V.ow = V.in_overlay = V.cw = V.btn = 0; memset(&V.at, 0, sizeof V.at); memset(V.down, 0, sizeof V.down); memset(V.tw, 0, sizeof V.tw); memset(&V.st, 0, sizeof V.st);
  pthread_mutex_unlock(&V.lock);
  SDL_Quit();
  return 0;
}

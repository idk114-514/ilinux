/*
 * mod_gles.c - Native Darwin OpenGL ES 3.0 / OpenGL hardware acceleration
 * module for ilinux (completely independent from Vulkan / MoltenVK).
 *
 * Pure C (uses dlopen on OpenGLES.framework + libobjc.A.dylib on iOS, or
 * OpenGL.framework / CGL on macOS arm64 for headless build/test parity).
 *
 * Architecture:
 *   - Guest loads standalone /ilx/lib/gles/libEGL.so.1 + libGLESv2.so.2
 *     (zero libc / libX11 link-time dependencies).
 *   - Every gl* entry point is resolved once via ILX_HC_GLES_GET_PROC and
 *     wrapped in the universal zero-JIT ARM64 host-function thunk table
 *     (ilx_hc_wrap_fn), forwarding all AAPCS64 integer/FP/stack arguments
 *     straight into Apple's native OpenGLES.framework (~50 ns/call).
 *   - Because iOS EAGLContext (and macOS offscreen CGL) has no default
 *     framebuffer 0, each EGLSurface owns an offscreen FBO (RGBA8 color
 *     renderbuffer + DEPTH24_STENCIL8 renderbuffer).  glBindFramebuffer(0),
 *     glGetIntegerv(*FRAMEBUFFER_BINDING), glDrawBuffers(GL_BACK),
 *     glReadBuffer(GL_BACK), and glInvalidateFramebuffer are transparently
 *     virtualized onto the surface FBO.
 *   - Window surfaces connect directly to the guest X11 server (Xvnc/Xvfb)
 *     via raw X11 wire protocol (GetGeometry + CreateGC + PutImage),
 *     reporting the real X11 root visual ID for EGL_NATIVE_VISUAL_ID and
 *     presenting swapped frames with automatic window-resize tracking.
 */
#ifdef ILX_MOD_GLES

#include "ilx.h"
#include "hostcall.h"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <unistd.h>

extern int ilx_net_sa_to_dw(const void *lxp, int lxlen, void *dwp, int *dwlen);

/* ---- GL constants (avoid system GL header collisions across iOS/macOS) ---- */
typedef unsigned int   GLenum_t;
typedef unsigned int   GLuint_t;
typedef int            GLint_t;
typedef int            GLsizei_t;
typedef unsigned char  GLboolean_t;
typedef float          GLfloat_t;
typedef double         GLdouble_t;

#define GL_COLOR_T                      0x1800
#define GL_DEPTH_T                      0x1801
#define GL_STENCIL_T                    0x1802
#define GL_BACK_T                       0x0405
#define GL_RGBA_T                       0x1908
#define GL_UNSIGNED_BYTE_T              0x1401
#define GL_RGBA8_T                      0x8058
#define GL_DEPTH24_STENCIL8_T           0x88F0
#define GL_VENDOR_T                     0x1F00
#define GL_RENDERER_T                   0x1F01
#define GL_VERSION_T                    0x1F02
#define GL_EXTENSIONS_T                 0x1F03
#define GL_SHADING_LANGUAGE_VERSION_T   0x8B8C
#define GL_PACK_ALIGNMENT_T             0x0D05
#define GL_PACK_ROW_LENGTH_T            0x0D02
#define GL_PIXEL_PACK_BUFFER_T          0x88EB
#define GL_PIXEL_PACK_BUFFER_BINDING_T  0x88ED
#define GL_FRAMEBUFFER_T                0x8D40
#define GL_READ_FRAMEBUFFER_T           0x8CA8
#define GL_DRAW_FRAMEBUFFER_T           0x8CA9
#define GL_FRAMEBUFFER_BINDING_T        0x8CA6
#define GL_READ_FRAMEBUFFER_BINDING_T   0x8CAA
#define GL_RENDERBUFFER_T               0x8D41
#define GL_COLOR_ATTACHMENT0_T          0x8CE0
#define GL_DEPTH_ATTACHMENT_T           0x8D00
#define GL_STENCIL_ATTACHMENT_T         0x8D20
#define GL_FRAMEBUFFER_COMPLETE_T       0x8CD5
#define GL_VERTEX_ARRAY_BINDING_T       0x85B5
#define GL_LOW_FLOAT_T                  0x8DF0
#define GL_HIGH_FLOAT_T                 0x8DF2
#define GL_LOW_INT_T                    0x8DF3
#define GL_HIGH_INT_T                   0x8DF5

/* ---- Core GL function pointers resolved from host OpenGLES/OpenGL ---- */
typedef void     (*pfn_glGenFramebuffers)(GLsizei_t, GLuint_t *);
typedef void     (*pfn_glDeleteFramebuffers)(GLsizei_t, const GLuint_t *);
typedef void     (*pfn_glBindFramebuffer)(GLenum_t, GLuint_t);
typedef void     (*pfn_glGenRenderbuffers)(GLsizei_t, GLuint_t *);
typedef void     (*pfn_glDeleteRenderbuffers)(GLsizei_t, const GLuint_t *);
typedef void     (*pfn_glBindRenderbuffer)(GLenum_t, GLuint_t);
typedef void     (*pfn_glRenderbufferStorage)(GLenum_t, GLenum_t, GLsizei_t, GLsizei_t);
typedef void     (*pfn_glFramebufferRenderbuffer)(GLenum_t, GLenum_t, GLenum_t, GLuint_t);
typedef GLenum_t (*pfn_glCheckFramebufferStatus)(GLenum_t);
typedef void     (*pfn_glGetIntegerv)(GLenum_t, GLint_t *);
typedef void     (*pfn_glBindBuffer)(GLenum_t, GLuint_t);
typedef void     (*pfn_glPixelStorei)(GLenum_t, GLint_t);
typedef void     (*pfn_glReadPixels)(GLint_t, GLint_t, GLsizei_t, GLsizei_t, GLenum_t, GLenum_t, void *);
typedef void     (*pfn_glViewport)(GLint_t, GLint_t, GLsizei_t, GLsizei_t);
typedef void     (*pfn_glScissor)(GLint_t, GLint_t, GLsizei_t, GLsizei_t);
typedef void     (*pfn_glFlush)(void);
typedef void     (*pfn_glFinish)(void);
typedef GLenum_t (*pfn_glGetError)(void);
typedef void     (*pfn_glDrawBuffers)(GLsizei_t, const GLenum_t *);
typedef void     (*pfn_glReadBuffer)(GLenum_t);
typedef void     (*pfn_glInvalidateFramebuffer)(GLenum_t, GLsizei_t, const GLenum_t *);
typedef void     (*pfn_glInvalidateSubFramebuffer)(GLenum_t, GLsizei_t, const GLenum_t *, GLint_t, GLint_t, GLsizei_t, GLsizei_t);
typedef const unsigned char *(*pfn_glGetString)(GLenum_t);
typedef const unsigned char *(*pfn_glGetStringi)(GLenum_t, GLuint_t);
typedef void     (*pfn_glShaderSource)(GLuint_t, GLsizei_t, const char *const *, const GLint_t *);
typedef void     (*pfn_glClearDepth)(GLdouble_t);
typedef void     (*pfn_glDepthRange)(GLdouble_t, GLdouble_t);
typedef void     (*pfn_glGenVertexArrays)(GLsizei_t, GLuint_t *);
typedef void     (*pfn_glDeleteVertexArrays)(GLsizei_t, const GLuint_t *);
typedef void     (*pfn_glBindVertexArray)(GLuint_t);

static int   g_gles_state; /* 0=uninit, 1=ready, -1=unavail */
static void *g_gles_lib;
static pthread_mutex_t g_gles_lock = PTHREAD_MUTEX_INITIALIZER;

static pfn_glGenFramebuffers          p_glGenFramebuffers;
static pfn_glDeleteFramebuffers       p_glDeleteFramebuffers;
static pfn_glBindFramebuffer          p_glBindFramebuffer;
static pfn_glGenRenderbuffers         p_glGenRenderbuffers;
static pfn_glDeleteRenderbuffers      p_glDeleteRenderbuffers;
static pfn_glBindRenderbuffer         p_glBindRenderbuffer;
static pfn_glRenderbufferStorage      p_glRenderbufferStorage;
static pfn_glFramebufferRenderbuffer  p_glFramebufferRenderbuffer;
static pfn_glCheckFramebufferStatus   p_glCheckFramebufferStatus;
static pfn_glGetIntegerv              p_glGetIntegerv;
static pfn_glBindBuffer               p_glBindBuffer;
static pfn_glPixelStorei              p_glPixelStorei;
static pfn_glReadPixels               p_glReadPixels;
static pfn_glViewport                 p_glViewport;
static pfn_glScissor                  p_glScissor;
static pfn_glFlush                    p_glFlush;
static pfn_glFinish                   p_glFinish;
static pfn_glGetError                 p_glGetError;
static pfn_glDrawBuffers              p_glDrawBuffers;
static pfn_glReadBuffer               p_glReadBuffer;
static pfn_glInvalidateFramebuffer    p_glInvalidateFramebuffer;
static pfn_glInvalidateSubFramebuffer p_glInvalidateSubFramebuffer;
static pfn_glGetString                p_glGetString;
static pfn_glGetStringi               p_glGetStringi;
static pfn_glShaderSource             p_glShaderSource;
#ifndef ILX_IOS
static pfn_glClearDepth               p_glClearDepth;
static pfn_glDepthRange               p_glDepthRange;
static pfn_glGenVertexArrays          p_glGenVertexArrays;
static pfn_glDeleteVertexArrays       p_glDeleteVertexArrays;
static pfn_glBindVertexArray          p_glBindVertexArray;
#endif

#ifdef ILX_IOS
/* ---- iOS EAGLContext via ObjC runtime (pure C, zero ObjC compiler dep) ---- */
typedef void *(*fn_objc_get_class)(const char *);
typedef void *(*fn_sel_register)(const char *);
typedef void *(*fn_pool_push)(void);
typedef void  (*fn_pool_pop)(void *);
typedef void *(*msg_id_0)(void *, void *);
typedef void *(*msg_id_u)(void *, void *, unsigned long);
typedef void *(*msg_id_u_id)(void *, void *, unsigned long, void *);
typedef unsigned char (*msg_bool_id)(void *, void *, void *);
typedef void  (*msg_void_0)(void *, void *);

static void              *g_eagl_msg_send;
static void              *g_cls_eagl_ctx;
static void              *g_sel_alloc;
static void              *g_sel_init_api;
static void              *g_sel_init_api_sg;
static void              *g_sel_sharegroup;
static void              *g_sel_set_cur;
static void              *g_sel_release;
static fn_pool_push       p_gles_pool_push;
static fn_pool_pop        p_gles_pool_pop;
#else
/* ---- macOS OpenGL.framework CGL backend (for headless M1 testing) ---- */
typedef int32_t (*fn_CGLChoosePixelFormat)(const int32_t *attribs, void **pix, int32_t *npix);
typedef int32_t (*fn_CGLDestroyPixelFormat)(void *pix);
typedef int32_t (*fn_CGLCreateContext)(void *pix, void *share, void **ctx);
typedef int32_t (*fn_CGLDestroyContext)(void *ctx);
typedef int32_t (*fn_CGLSetCurrentContext)(void *ctx);

static fn_CGLChoosePixelFormat  p_CGLChoosePixelFormat;
static fn_CGLDestroyPixelFormat p_CGLDestroyPixelFormat;
static fn_CGLCreateContext      p_CGLCreateContext;
static fn_CGLDestroyContext     p_CGLDestroyContext;
static fn_CGLSetCurrentContext  p_CGLSetCurrentContext;
#endif

/* ---- Context & Surface Tables ---- */
#define ILX_GLES_MAX_CTX   32
#define ILX_GLES_MAX_SURF  64

typedef struct {
    int      used;
    int      pending_destroy;
    uint32_t id;
    int      major;       /* 2 or 3 */
    void    *native_ctx;  /* EAGLContext* (iOS) or CGLContextObj (macOS) */
#ifndef ILX_IOS
    GLuint_t default_vao; /* Required on macOS 3.2 Core profile for VAO-0 callers */
#endif
} ilx_gles_ctx_t;

typedef struct {
    int      used;
    int      pending_destroy;
    uint32_t id;
    int      kind;        /* 0=pbuffer, 1=x11_window */
    uint32_t w;
    uint32_t h;
    uint32_t fbo;
    uint32_t color_rb;
    uint32_t ds_rb;
    uint32_t fbo_w;
    uint32_t fbo_h;
    uint32_t fbo_ctx_id;
    int      viewport_set;
    /* X11 presentation state (kind == 1) */
    uint32_t x11_win;
    int      x11_fd;
    uint32_t x11_rid_base;
    uint32_t x11_gc;
    int      x11_gc_ready;
    uint8_t  x11_depth;
    /* Reusable pixel readback / PutImage buffers */
    uint32_t frame_cnt;
    uint8_t *read_buf;
    size_t   read_cap;
    uint8_t *x11_buf;
    size_t   x11_cap;
} ilx_gles_surf_t;

static ilx_gles_ctx_t  g_ctxs[ILX_GLES_MAX_CTX];
static ilx_gles_surf_t g_surfs[ILX_GLES_MAX_SURF];
static uint32_t        g_next_ctx_id  = 1;
static uint32_t        g_next_surf_id = 1;

static __thread ilx_gles_ctx_t  *tls_ctx;
static __thread ilx_gles_surf_t *tls_draw;
static __thread ilx_gles_surf_t *tls_read;
static __thread GLuint_t         tls_user_draw_fbo;
static __thread GLuint_t         tls_user_read_fbo;
#ifndef ILX_IOS
static __thread GLuint_t         tls_user_vao;
#endif

/* ---- Minimal self-contained X11 wire-protocol client ---- */
static ssize_t gles_x11_write_all(int fd, const void *buf, size_t n)
{
    const uint8_t *p = (const uint8_t *)buf;
    size_t sent = 0;
    while (sent < n) {
        ssize_t w = write(fd, p + sent, n - sent);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) return -1;
        sent += (size_t)w;
    }
    return (ssize_t)sent;
}

static ssize_t gles_x11_read_all(int fd, void *buf, size_t n)
{
    uint8_t *p = (uint8_t *)buf;
    size_t got = 0;
    while (got < n) {
        ssize_t r = read(fd, p + got, n - got);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return -1;
        got += (size_t)r;
    }
    return (ssize_t)got;
}

static int gles_x11_connect(uint32_t *rid_base_out, uint32_t *root_vis_out, uint8_t *root_depth_out)
{
    const char *disp = getenv("DISPLAY");
    if (!disp || !disp[0]) disp = ":0";
    const char *colon = strrchr(disp, ':');
    int dnum = colon ? atoi(colon + 1) : 0;
    if (dnum < 0 || dnum > 99) dnum = 0;

    int fd = -1;
    if (!colon || colon == disp || strncmp(disp, "unix:", 5) == 0 || strncmp(disp, "local:", 6) == 0) {
        struct { uint16_t fam; char path[108]; } lx;
        memset(&lx, 0, sizeof lx);
        lx.fam = 1; /* AF_UNIX */
        int pl = snprintf(lx.path, sizeof lx.path, "/tmp/.X11-unix/X%d", dnum);
        char dw[128];
        int dwlen = (int)sizeof dw;
        if (ilx_net_sa_to_dw(&lx, 2 + pl + 1, dw, &dwlen) == 0) {
            fd = socket(AF_UNIX, SOCK_STREAM, 0);
            if (fd >= 0 && connect(fd, (const struct sockaddr *)dw, (socklen_t)dwlen) != 0) {
                close(fd); fd = -1;
            }
        }
    }
    if (fd < 0) {
        fd = socket(AF_INET, SOCK_STREAM, 0);
        if (fd >= 0) {
            struct sockaddr_in sin;
            memset(&sin, 0, sizeof sin);
            sin.sin_family = AF_INET;
            sin.sin_port = htons((uint16_t)(6000 + dnum));
            sin.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
            if (connect(fd, (const struct sockaddr *)&sin, sizeof sin) != 0) {
                close(fd); fd = -1;
            }
        }
    }
    if (fd < 0) return -1;
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);

    uint8_t setup[12] = { 'l', 0, 11, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
    if (gles_x11_write_all(fd, setup, sizeof setup) < 0) { close(fd); return -1; }
    uint8_t rhdr[8];
    if (gles_x11_read_all(fd, rhdr, 8) < 0 || rhdr[0] != 1) { close(fd); return -1; }
    uint16_t extra_words = (uint16_t)(rhdr[6] | ((uint16_t)rhdr[7] << 8));
    size_t extra_bytes = (size_t)extra_words * 4;
    uint8_t *body = (uint8_t *)malloc(extra_bytes ? extra_bytes : 4);
    if (!body) { close(fd); return -1; }
    if (extra_bytes > 0 && gles_x11_read_all(fd, body, extra_bytes) < 0) {
        free(body); close(fd); return -1;
    }
    if (rid_base_out && extra_bytes >= 8) {
        uint32_t base = 0;
        memcpy(&base, body + 4, 4);
        *rid_base_out = base;
    }
    if (extra_bytes >= 32) {
        uint16_t vendor_len = 0;
        memcpy(&vendor_len, body + 16, 2);
        uint8_t num_formats = body[21];
        size_t pad_vendor = ((size_t)vendor_len + 3u) & ~3u;
        size_t screen_off = 32 + pad_vendor + (size_t)num_formats * 8;
        if (screen_off + 40 <= extra_bytes) {
            if (root_vis_out) {
                uint32_t vis = 0;
                memcpy(&vis, body + screen_off + 32, 4);
                *root_vis_out = vis;
            }
            if (root_depth_out) {
                *root_depth_out = body[screen_off + 38];
            }
        }
    }
    free(body);
    return fd;
}

static void gles_x11_drain(int fd)
{
    if (fd < 0) return;
    struct pollfd pfd = { .fd = fd, .events = POLLIN };
    uint8_t trash[256];
    while (poll(&pfd, 1, 0) > 0 && (pfd.revents & POLLIN)) {
        ssize_t r = read(fd, trash, sizeof trash);
        if (r <= 0) break;
    }
}

static int gles_x11_get_geometry(int fd, uint32_t win, uint32_t *w, uint32_t *h, uint8_t *depth)
{
    if (fd < 0 || !win) return -1;
    gles_x11_drain(fd);
    uint8_t req[8];
    req[0] = 14; req[1] = 0; req[2] = 2; req[3] = 0;
    memcpy(req + 4, &win, 4);
    if (gles_x11_write_all(fd, req, 8) < 0) return -1;
    for (int tries = 0; tries < 16; tries++) {
        uint8_t rep[32];
        if (gles_x11_read_all(fd, rep, 32) < 0) return -1;
        if (rep[0] == 0) return -1;
        if (rep[0] == 1) {
            uint16_t rw = 0, rh = 0;
            memcpy(&rw, rep + 16, 2);
            memcpy(&rh, rep + 18, 2);
            if (depth) *depth = rep[1];
            if (w) *w = rw;
            if (h) *h = rh;
            return 0;
        }
    }
    return -1;
}

static void gles_x11_create_gc(int fd, uint32_t gc_id, uint32_t win)
{
    if (fd < 0 || !win) return;
    uint8_t req[16];
    memset(req, 0, sizeof req);
    req[0] = 55; req[1] = 0; req[2] = 4; req[3] = 0;
    memcpy(req + 4, &gc_id, 4);
    memcpy(req + 8, &win, 4);
    (void)gles_x11_write_all(fd, req, sizeof req);
}

static void gles_x11_put_bgra(int fd, uint32_t win, uint32_t gc_id, uint8_t depth,
                              uint32_t w, uint32_t h, const uint8_t *bgra)
{
    if (fd < 0 || !win || !bgra || w == 0 || h == 0) return;
    size_t row_bytes = (size_t)w * 4;
    uint32_t max_rows = (uint32_t)(56000 / (row_bytes ? row_bytes : 1));
    if (max_rows < 1) max_rows = 1;
    if (max_rows > h) max_rows = h;

    for (uint32_t y = 0; y < h; y += max_rows) {
        uint32_t cur_h = (y + max_rows <= h) ? max_rows : (h - y);
        size_t chunk = (size_t)cur_h * row_bytes;
        uint16_t req_words = (uint16_t)((24 + chunk) / 4);
        uint8_t hdr[24];
        memset(hdr, 0, sizeof hdr);
        hdr[0] = 72; /* PutImage */
        hdr[1] = 2;  /* ZPixmap */
        memcpy(hdr + 2, &req_words, 2);
        memcpy(hdr + 4, &win, 4);
        memcpy(hdr + 8, &gc_id, 4);
        uint16_t uw = (uint16_t)w, uh = (uint16_t)cur_h;
        int16_t dy = (int16_t)y;
        memcpy(hdr + 12, &uw, 2);
        memcpy(hdr + 14, &uh, 2);
        memcpy(hdr + 18, &dy, 2);
        hdr[21] = depth ? depth : 24;

        const uint8_t *src = bgra + (size_t)y * row_bytes;
        size_t need = 24 + chunk, done = 0;
        while (done < need) {
            struct iovec cur[2];
            int nio = 0;
            if (done < 24) {
                cur[0].iov_base = hdr + done; cur[0].iov_len = 24 - done;
                cur[1].iov_base = (void *)src; cur[1].iov_len = chunk;
                nio = 2;
            } else {
                cur[0].iov_base = (void *)(src + (done - 24));
                cur[0].iov_len = need - done;
                nio = 1;
            }
            ssize_t r = writev(fd, cur, nio);
            if (r < 0 && errno == EINTR) continue;
            if (r <= 0) return;
            done += (size_t)r;
        }
    }
}

/* ---- Backend Initialization ---- */
static int gles_ensure_loaded(void)
{
    if (g_gles_state) return g_gles_state > 0 ? 0 : -1;
    pthread_mutex_lock(&g_gles_lock);
    if (g_gles_state) {
        int r = g_gles_state > 0 ? 0 : -1;
        pthread_mutex_unlock(&g_gles_lock);
        return r;
    }

#ifdef ILX_IOS
    void *h = dlopen("/System/Library/Frameworks/OpenGLES.framework/OpenGLES", RTLD_LAZY);
    void *objc = dlopen("/usr/lib/libobjc.A.dylib", RTLD_LAZY);
    if (!h || !objc) {
        g_gles_state = -1;
        pthread_mutex_unlock(&g_gles_lock);
        return -1;
    }
    fn_objc_get_class p_get_cls = (fn_objc_get_class)dlsym(objc, "objc_getClass");
    fn_sel_register   p_sel_reg = (fn_sel_register)dlsym(objc, "sel_registerName");
    g_eagl_msg_send   = dlsym(objc, "objc_msgSend");
    p_gles_pool_push  = (fn_pool_push)dlsym(objc, "objc_autoreleasePoolPush");
    p_gles_pool_pop   = (fn_pool_pop)dlsym(objc, "objc_autoreleasePoolPop");
    if (!p_get_cls || !p_sel_reg || !g_eagl_msg_send) {
        g_gles_state = -1;
        pthread_mutex_unlock(&g_gles_lock);
        return -1;
    }
    g_cls_eagl_ctx    = p_get_cls("EAGLContext");
    g_sel_alloc       = p_sel_reg("alloc");
    g_sel_init_api    = p_sel_reg("initWithAPI:");
    g_sel_init_api_sg = p_sel_reg("initWithAPI:sharegroup:");
    g_sel_sharegroup  = p_sel_reg("sharegroup");
    g_sel_set_cur     = p_sel_reg("setCurrentContext:");
    g_sel_release     = p_sel_reg("release");
    if (!g_cls_eagl_ctx) {
        g_gles_state = -1;
        pthread_mutex_unlock(&g_gles_lock);
        return -1;
    }
#else
    void *h = dlopen("/System/Library/Frameworks/OpenGL.framework/OpenGL", RTLD_LAZY);
    if (!h) {
        g_gles_state = -1;
        pthread_mutex_unlock(&g_gles_lock);
        return -1;
    }
    p_CGLChoosePixelFormat  = (fn_CGLChoosePixelFormat)dlsym(h, "CGLChoosePixelFormat");
    p_CGLDestroyPixelFormat = (fn_CGLDestroyPixelFormat)dlsym(h, "CGLDestroyPixelFormat");
    p_CGLCreateContext      = (fn_CGLCreateContext)dlsym(h, "CGLCreateContext");
    p_CGLDestroyContext     = (fn_CGLDestroyContext)dlsym(h, "CGLDestroyContext");
    p_CGLSetCurrentContext  = (fn_CGLSetCurrentContext)dlsym(h, "CGLSetCurrentContext");
    if (!p_CGLChoosePixelFormat || !p_CGLCreateContext || !p_CGLSetCurrentContext) {
        g_gles_state = -1;
        pthread_mutex_unlock(&g_gles_lock);
        return -1;
    }
#endif

    g_gles_lib = h;
    p_glGenFramebuffers          = (pfn_glGenFramebuffers)dlsym(h, "glGenFramebuffers");
    p_glDeleteFramebuffers       = (pfn_glDeleteFramebuffers)dlsym(h, "glDeleteFramebuffers");
    p_glBindFramebuffer          = (pfn_glBindFramebuffer)dlsym(h, "glBindFramebuffer");
    p_glGenRenderbuffers         = (pfn_glGenRenderbuffers)dlsym(h, "glGenRenderbuffers");
    p_glDeleteRenderbuffers      = (pfn_glDeleteRenderbuffers)dlsym(h, "glDeleteRenderbuffers");
    p_glBindRenderbuffer         = (pfn_glBindRenderbuffer)dlsym(h, "glBindRenderbuffer");
    p_glRenderbufferStorage      = (pfn_glRenderbufferStorage)dlsym(h, "glRenderbufferStorage");
    p_glFramebufferRenderbuffer  = (pfn_glFramebufferRenderbuffer)dlsym(h, "glFramebufferRenderbuffer");
    p_glCheckFramebufferStatus   = (pfn_glCheckFramebufferStatus)dlsym(h, "glCheckFramebufferStatus");
    p_glGetIntegerv              = (pfn_glGetIntegerv)dlsym(h, "glGetIntegerv");
    p_glBindBuffer               = (pfn_glBindBuffer)dlsym(h, "glBindBuffer");
    p_glPixelStorei              = (pfn_glPixelStorei)dlsym(h, "glPixelStorei");
    p_glReadPixels               = (pfn_glReadPixels)dlsym(h, "glReadPixels");
    p_glViewport                 = (pfn_glViewport)dlsym(h, "glViewport");
    p_glScissor                  = (pfn_glScissor)dlsym(h, "glScissor");
    p_glFlush                    = (pfn_glFlush)dlsym(h, "glFlush");
    p_glFinish                   = (pfn_glFinish)dlsym(h, "glFinish");
    p_glGetError                 = (pfn_glGetError)dlsym(h, "glGetError");
    p_glDrawBuffers              = (pfn_glDrawBuffers)dlsym(h, "glDrawBuffers");
    p_glReadBuffer               = (pfn_glReadBuffer)dlsym(h, "glReadBuffer");
    p_glInvalidateFramebuffer    = (pfn_glInvalidateFramebuffer)dlsym(h, "glInvalidateFramebuffer");
    p_glInvalidateSubFramebuffer = (pfn_glInvalidateSubFramebuffer)dlsym(h, "glInvalidateSubFramebuffer");
    p_glGetString                = (pfn_glGetString)dlsym(h, "glGetString");
    p_glGetStringi               = (pfn_glGetStringi)dlsym(h, "glGetStringi");
    p_glShaderSource             = (pfn_glShaderSource)dlsym(h, "glShaderSource");
#ifndef ILX_IOS
    p_glClearDepth               = (pfn_glClearDepth)dlsym(h, "glClearDepth");
    p_glDepthRange               = (pfn_glDepthRange)dlsym(h, "glDepthRange");
    p_glGenVertexArrays          = (pfn_glGenVertexArrays)dlsym(h, "glGenVertexArrays");
    p_glDeleteVertexArrays       = (pfn_glDeleteVertexArrays)dlsym(h, "glDeleteVertexArrays");
    p_glBindVertexArray          = (pfn_glBindVertexArray)dlsym(h, "glBindVertexArray");
#endif

    if (!p_glGenFramebuffers || !p_glBindFramebuffer || !p_glReadPixels) {
        g_gles_state = -1;
        pthread_mutex_unlock(&g_gles_lock);
        return -1;
    }
    g_gles_state = 1;
    pthread_mutex_unlock(&g_gles_lock);
    return 0;
}

/* ---- Lookup Helpers ---- */
static ilx_gles_ctx_t *gles_find_ctx(uint32_t id)
{
    if (!id) return NULL;
    for (int i = 0; i < ILX_GLES_MAX_CTX; i++)
        if (g_ctxs[i].used && g_ctxs[i].id == id) return &g_ctxs[i];
    return NULL;
}

static ilx_gles_surf_t *gles_find_surf(uint32_t id)
{
    if (!id) return NULL;
    for (int i = 0; i < ILX_GLES_MAX_SURF; i++)
        if (g_surfs[i].used && g_surfs[i].id == id) return &g_surfs[i];
    return NULL;
}

/* Ensure backing offscreen FBO exists & matches (w, h) on the currently active GL context. */
static int gles_ensure_surf_fbo(ilx_gles_surf_t *s, ilx_gles_ctx_t *c)
{
    if (!s || !c) return 0;
    uint32_t w = s->w ? s->w : 1;
    uint32_t h = s->h ? s->h : 1;
    if (w > 8192) w = 8192;
    if (h > 8192) h = 8192;

    if (s->fbo && s->fbo_ctx_id == c->id && s->fbo_w == w && s->fbo_h == h)
        return 0;

    GLint_t prev_rb = 0;
    if (p_glGetIntegerv) p_glGetIntegerv(0x8CA7 /* GL_RENDERBUFFER_BINDING */, &prev_rb);

    if (!s->fbo || s->fbo_ctx_id != c->id) {
        if (!s->color_rb) p_glGenRenderbuffers(1, &s->color_rb);
        if (!s->ds_rb)    p_glGenRenderbuffers(1, &s->ds_rb);
        p_glGenFramebuffers(1, &s->fbo);
        s->fbo_ctx_id = c->id;
        s->fbo_w = 0;
        s->fbo_h = 0;
    }

    if (s->fbo_w != w || s->fbo_h != h) {
        p_glBindRenderbuffer(GL_RENDERBUFFER_T, s->color_rb);
        p_glRenderbufferStorage(GL_RENDERBUFFER_T, GL_RGBA8_T, (GLsizei_t)w, (GLsizei_t)h);

        p_glBindRenderbuffer(GL_RENDERBUFFER_T, s->ds_rb);
        p_glRenderbufferStorage(GL_RENDERBUFFER_T, GL_DEPTH24_STENCIL8_T, (GLsizei_t)w, (GLsizei_t)h);

        p_glBindFramebuffer(GL_FRAMEBUFFER_T, s->fbo);
        p_glFramebufferRenderbuffer(GL_FRAMEBUFFER_T, GL_COLOR_ATTACHMENT0_T,
                                    GL_RENDERBUFFER_T, s->color_rb);
        p_glFramebufferRenderbuffer(GL_FRAMEBUFFER_T, GL_DEPTH_ATTACHMENT_T,
                                    GL_RENDERBUFFER_T, s->ds_rb);
        p_glFramebufferRenderbuffer(GL_FRAMEBUFFER_T, GL_STENCIL_ATTACHMENT_T,
                                    GL_RENDERBUFFER_T, s->ds_rb);
        s->fbo_w = w;
        s->fbo_h = h;
    }

    p_glBindRenderbuffer(GL_RENDERBUFFER_T, (GLuint_t)prev_rb);
    return 0;
}

/* ---- Host-side GL Wrappers (Virtualize Default FBO 0 + Safe Callbacks) ---- */
static void host_glBindFramebuffer(GLenum_t target, GLuint_t fb)
{
    if (!p_glBindFramebuffer) return;
    if (target == GL_FRAMEBUFFER_T) {
        tls_user_draw_fbo = fb;
        tls_user_read_fbo = fb;
        if (fb == 0) {
            GLuint_t df = tls_draw ? tls_draw->fbo : 0;
            GLuint_t rf = tls_read ? tls_read->fbo : df;
            if (df == rf) {
                p_glBindFramebuffer(GL_FRAMEBUFFER_T, df);
            } else {
                p_glBindFramebuffer(GL_DRAW_FRAMEBUFFER_T, df);
                p_glBindFramebuffer(GL_READ_FRAMEBUFFER_T, rf);
            }
            return;
        }
    } else if (target == GL_DRAW_FRAMEBUFFER_T) {
        tls_user_draw_fbo = fb;
        if (fb == 0) {
            p_glBindFramebuffer(GL_DRAW_FRAMEBUFFER_T, tls_draw ? tls_draw->fbo : 0);
            return;
        }
    } else if (target == GL_READ_FRAMEBUFFER_T) {
        tls_user_read_fbo = fb;
        if (fb == 0) {
            p_glBindFramebuffer(GL_READ_FRAMEBUFFER_T, tls_read ? tls_read->fbo : 0);
            return;
        }
    }
    p_glBindFramebuffer(target, fb);
}

static void host_glGetIntegerv(GLenum_t pname, GLint_t *data)
{
    if (!data) return;
    if (pname == GL_FRAMEBUFFER_BINDING_T) {
        *data = (GLint_t)tls_user_draw_fbo;
        return;
    }
    if (pname == GL_READ_FRAMEBUFFER_BINDING_T) {
        *data = (GLint_t)tls_user_read_fbo;
        return;
    }
#ifndef ILX_IOS
    if (pname == GL_VERTEX_ARRAY_BINDING_T && tls_ctx && tls_ctx->major >= 3) {
        *data = (GLint_t)tls_user_vao;
        return;
    }
#endif
    if (p_glGetIntegerv) p_glGetIntegerv(pname, data);
}

static void host_glDeleteFramebuffers(GLsizei_t n, const GLuint_t *fbs)
{
    if (!p_glDeleteFramebuffers || !fbs || n <= 0) return;
    GLuint_t draw_fbo = tls_draw ? tls_draw->fbo : 0;
    GLuint_t read_fbo = tls_read ? tls_read->fbo : 0;
    for (GLsizei_t i = 0; i < n; i++) {
        GLuint_t id = fbs[i];
        if (!id || id == draw_fbo || id == read_fbo) continue;
        p_glDeleteFramebuffers(1, &id);
        if (tls_user_draw_fbo == id) {
            tls_user_draw_fbo = 0;
            if (draw_fbo) p_glBindFramebuffer(GL_DRAW_FRAMEBUFFER_T, draw_fbo);
        }
        if (tls_user_read_fbo == id) {
            tls_user_read_fbo = 0;
            if (read_fbo) p_glBindFramebuffer(GL_READ_FRAMEBUFFER_T, read_fbo);
        }
    }
}

static void host_glDrawBuffers(GLsizei_t n, const GLenum_t *bufs)
{
    if (!p_glDrawBuffers) return;
    if (tls_user_draw_fbo == 0 && bufs && n > 0 && n <= 16) {
        GLenum_t tmp[16];
        for (GLsizei_t i = 0; i < n; i++)
            tmp[i] = (bufs[i] == GL_BACK_T) ? GL_COLOR_ATTACHMENT0_T : bufs[i];
        p_glDrawBuffers(n, tmp);
        return;
    }
    p_glDrawBuffers(n, bufs);
}

static void host_glReadBuffer(GLenum_t mode)
{
    if (!p_glReadBuffer) return;
    if (tls_user_read_fbo == 0 && mode == GL_BACK_T)
        mode = GL_COLOR_ATTACHMENT0_T;
    p_glReadBuffer(mode);
}

static void map_default_attachments(GLsizei_t n, const GLenum_t *in, GLenum_t *out)
{
    for (GLsizei_t i = 0; i < n; i++) {
        if (in[i] == GL_COLOR_T)        out[i] = GL_COLOR_ATTACHMENT0_T;
        else if (in[i] == GL_DEPTH_T)   out[i] = GL_DEPTH_ATTACHMENT_T;
        else if (in[i] == GL_STENCIL_T) out[i] = GL_STENCIL_ATTACHMENT_T;
        else                            out[i] = in[i];
    }
}

static void host_glInvalidateFramebuffer(GLenum_t target, GLsizei_t n, const GLenum_t *atts)
{
    if (!p_glInvalidateFramebuffer) return;
    int is_def = (target == GL_READ_FRAMEBUFFER_T) ? (tls_user_read_fbo == 0) : (tls_user_draw_fbo == 0);
    if (is_def && atts && n > 0 && n <= 16) {
        GLenum_t tmp[16];
        map_default_attachments(n, atts, tmp);
        p_glInvalidateFramebuffer(target, n, tmp);
        return;
    }
    p_glInvalidateFramebuffer(target, n, atts);
}

static void host_glInvalidateSubFramebuffer(GLenum_t target, GLsizei_t n, const GLenum_t *atts,
                                            GLint_t x, GLint_t y, GLsizei_t w, GLsizei_t h)
{
    if (!p_glInvalidateSubFramebuffer) return;
    int is_def = (target == GL_READ_FRAMEBUFFER_T) ? (tls_user_read_fbo == 0) : (tls_user_draw_fbo == 0);
    if (is_def && atts && n > 0 && n <= 16) {
        GLenum_t tmp[16];
        map_default_attachments(n, atts, tmp);
        p_glInvalidateSubFramebuffer(target, n, tmp, x, y, w, h);
        return;
    }
    p_glInvalidateSubFramebuffer(target, n, atts, x, y, w, h);
}

/* Ignore guest debug callback pointer (host cannot directly invoke guest code). */
static void host_glDebugMessageCallback(void *cb, const void *userParam)
{
    (void)cb; (void)userParam;
}

#ifndef ILX_IOS
/* ---- macOS Desktop OpenGL -> GLES 2.0/3.0 compatibility shims (for M1 test host) ---- */
static void host_glClearDepthf(GLfloat_t d)
{
    if (p_glClearDepth) p_glClearDepth((GLdouble_t)d);
}

static void host_glDepthRangef(GLfloat_t n, GLfloat_t f)
{
    if (p_glDepthRange) p_glDepthRange((GLdouble_t)n, (GLdouble_t)f);
}

static void host_glReleaseShaderCompiler(void) {}

static void host_glGetShaderPrecisionFormat(GLenum_t st, GLenum_t pt, GLint_t *range, GLint_t *prec)
{
    (void)st;
    if (pt >= GL_LOW_INT_T && pt <= GL_HIGH_INT_T) {
        if (range) { range[0] = 31; range[1] = 30; }
        if (prec)  *prec = 0;
    } else {
        if (range) { range[0] = 127; range[1] = 127; }
        if (prec)  *prec = 23;
    }
}

static void host_glBindVertexArray(GLuint_t vao)
{
    if (!p_glBindVertexArray) return;
    tls_user_vao = vao;
    if (vao == 0 && tls_ctx && tls_ctx->default_vao)
        p_glBindVertexArray(tls_ctx->default_vao);
    else
        p_glBindVertexArray(vao);
}

static const unsigned char *host_glGetString(GLenum_t name)
{
    if (!p_glGetString) return NULL;
    if (name == GL_VERSION_T) {
        int maj = (tls_ctx && tls_ctx->major >= 3) ? 3 : 2;
        return (const unsigned char *)(maj >= 3 ? "OpenGL ES 3.0 (macOS OpenGL)"
                                                : "OpenGL ES 2.0 (macOS OpenGL)");
    }
    if (name == GL_SHADING_LANGUAGE_VERSION_T) {
        int maj = (tls_ctx && tls_ctx->major >= 3) ? 3 : 2;
        return (const unsigned char *)(maj >= 3 ? "OpenGL ES GLSL ES 3.00"
                                                : "OpenGL ES GLSL ES 1.00");
    }
    return p_glGetString(name);
}

/* Strip GLES precision declarations & adapt #version on macOS desktop OpenGL. */
static void host_glShaderSource(GLuint_t shader, GLsizei_t count,
                                const char *const *strings, const GLint_t *lengths)
{
    if (!p_glShaderSource || count <= 0 || !strings) return;
    size_t total = 0;
    for (GLsizei_t i = 0; i < count; i++) {
        if (!strings[i]) continue;
        total += (lengths && lengths[i] >= 0) ? (size_t)lengths[i] : strlen(strings[i]);
    }
    char *src = (char *)malloc(total + 1);
    if (!src) { p_glShaderSource(shader, count, strings, lengths); return; }
    size_t off = 0;
    for (GLsizei_t i = 0; i < count; i++) {
        if (!strings[i]) continue;
        size_t len = (lengths && lengths[i] >= 0) ? (size_t)lengths[i] : strlen(strings[i]);
        memcpy(src + off, strings[i], len);
        off += len;
    }
    src[off] = 0;

    int is_es3 = (strstr(src, "300 es") != NULL) || (tls_ctx && tls_ctx->major >= 3);
    size_t outcap = total + 256;
    char *out = (char *)malloc(outcap);
    if (!out) { free(src); p_glShaderSource(shader, count, strings, lengths); return; }
    size_t o = 0;
    if (is_es3) {
        o += (size_t)snprintf(out + o, outcap - o, "#version 330 core\n");
    } else {
        o += (size_t)snprintf(out + o, outcap - o, "#version 120\n");
    }
    o += (size_t)snprintf(out + o, outcap - o,
                          "#define lowp\n#define mediump\n#define highp\n");

    const char *p = src;
    while (*p) {
        const char *nl = strchr(p, '\n');
        size_t llen = nl ? (size_t)(nl - p + 1) : strlen(p);
        const char *q = p;
        while (*q == ' ' || *q == '\t') q++;
        int skip = 0;
        if (strncmp(q, "#version", 8) == 0) skip = 1;
        else if (strncmp(q, "precision ", 10) == 0 || strncmp(q, "precision\t", 10) == 0) skip = 1;
        if (!skip) {
            if (o + llen + 1 >= outcap) {
                outcap = (o + llen + 1) * 2;
                char *n = (char *)realloc(out, outcap);
                if (!n) break;
                out = n;
            }
            memcpy(out + o, p, llen);
            o += llen;
        }
        p += llen;
    }
    out[o] = 0;
    const char *arr[1] = { out };
    GLint_t larr[1] = { (GLint_t)o };
    p_glShaderSource(shader, 1, arr, larr);
    free(out);
    free(src);
}
#endif /* !ILX_IOS */

/* ---- Host Proc Resolution -> ARM64 Thunk Wrapped Pointer ---- */
static void *gles_get_proc(const char *name)
{
    if (!name || !name[0]) return NULL;
    if (gles_ensure_loaded() != 0) return NULL;

    /* Always wrap virtualized / safety-critical entry points. */
    if (strcmp(name, "glBindFramebuffer") == 0)         return ilx_hc_wrap_fn((void *)host_glBindFramebuffer);
    if (strcmp(name, "glGetIntegerv") == 0)             return ilx_hc_wrap_fn((void *)host_glGetIntegerv);
    if (strcmp(name, "glDeleteFramebuffers") == 0)      return ilx_hc_wrap_fn((void *)host_glDeleteFramebuffers);
    if (strcmp(name, "glDrawBuffers") == 0)             return ilx_hc_wrap_fn((void *)host_glDrawBuffers);
    if (strcmp(name, "glReadBuffer") == 0)              return ilx_hc_wrap_fn((void *)host_glReadBuffer);
    if (strcmp(name, "glInvalidateFramebuffer") == 0)   return ilx_hc_wrap_fn((void *)host_glInvalidateFramebuffer);
    if (strcmp(name, "glInvalidateSubFramebuffer") == 0) return ilx_hc_wrap_fn((void *)host_glInvalidateSubFramebuffer);
    if (strcmp(name, "glDebugMessageCallback") == 0 ||
        strcmp(name, "glDebugMessageCallbackKHR") == 0) return ilx_hc_wrap_fn((void *)host_glDebugMessageCallback);

#ifndef ILX_IOS
    if (strcmp(name, "glClearDepthf") == 0)             return ilx_hc_wrap_fn((void *)host_glClearDepthf);
    if (strcmp(name, "glDepthRangef") == 0)             return ilx_hc_wrap_fn((void *)host_glDepthRangef);
    if (strcmp(name, "glReleaseShaderCompiler") == 0)   return ilx_hc_wrap_fn((void *)host_glReleaseShaderCompiler);
    if (strcmp(name, "glGetShaderPrecisionFormat") == 0) return ilx_hc_wrap_fn((void *)host_glGetShaderPrecisionFormat);
    if (strcmp(name, "glGetString") == 0)               return ilx_hc_wrap_fn((void *)host_glGetString);
    if (strcmp(name, "glShaderSource") == 0)            return ilx_hc_wrap_fn((void *)host_glShaderSource);
    if (strcmp(name, "glBindVertexArray") == 0)         return ilx_hc_wrap_fn((void *)host_glBindVertexArray);
#endif

    void *fn = dlsym(g_gles_lib, name);
#ifdef ILX_IOS
    /* On iOS OpenGLES.framework, some ES2 OES/EXT names omit or add suffixes. */
    if (!fn && strcmp(name, "glGenVertexArraysOES") == 0)    fn = dlsym(g_gles_lib, "glGenVertexArrays");
    if (!fn && strcmp(name, "glBindVertexArrayOES") == 0)    fn = dlsym(g_gles_lib, "glBindVertexArray");
    if (!fn && strcmp(name, "glDeleteVertexArraysOES") == 0) fn = dlsym(g_gles_lib, "glDeleteVertexArrays");
    if (!fn && strcmp(name, "glMapBufferRangeEXT") == 0)     fn = dlsym(g_gles_lib, "glMapBufferRange");
    if (!fn && strcmp(name, "glUnmapBufferOES") == 0)        fn = dlsym(g_gles_lib, "glUnmapBuffer");
#endif
    if (!fn) return NULL;
    return ilx_hc_wrap_fn(fn);
}

/* ---- Context / Surface Lifecycle Ops ---- */
static int64_t gles_create_ctx(uint64_t major, uint64_t share_id)
{
    if (gles_ensure_loaded() != 0) return -ILX_ENOSYS;
    if (major < 2) major = 2;
    if (major > 3) major = 3;

    pthread_mutex_lock(&g_gles_lock);
    ilx_gles_ctx_t *slot = NULL;
    for (int i = 0; i < ILX_GLES_MAX_CTX; i++) {
        if (!g_ctxs[i].used) { slot = &g_ctxs[i]; break; }
    }
    if (!slot) { pthread_mutex_unlock(&g_gles_lock); return -ILX_ENOMEM; }

    ilx_gles_ctx_t *share = share_id ? gles_find_ctx((uint32_t)share_id) : NULL;
    void *native = NULL;

#ifdef ILX_IOS
    void *pool = p_gles_pool_push ? p_gles_pool_push() : NULL;
    void *sg = NULL;
    if (share && share->native_ctx)
        sg = ((msg_id_0)g_eagl_msg_send)(share->native_ctx, g_sel_sharegroup);

    /* On iOS, EAGL OpenGLES3 is strictly backwards-compatible with ES2 and
       natively supports GL_READ_FRAMEBUFFER, GL_RGBA8, GL_DEPTH24_STENCIL8,
       and both GLSL ES 1.00 and 3.00 es. Prefer API 3 with fallback to 2. */
    unsigned long req_api = 3UL;
    void *obj = ((msg_id_0)g_eagl_msg_send)(g_cls_eagl_ctx, g_sel_alloc);
    if (obj) {
        if (sg) native = ((msg_id_u_id)g_eagl_msg_send)(obj, g_sel_init_api_sg, req_api, sg);
        else    native = ((msg_id_u)g_eagl_msg_send)(obj, g_sel_init_api, req_api);
    }
    if (!native) {
        obj = ((msg_id_0)g_eagl_msg_send)(g_cls_eagl_ctx, g_sel_alloc);
        if (obj) {
            if (sg) native = ((msg_id_u_id)g_eagl_msg_send)(obj, g_sel_init_api_sg, 2UL, sg);
            else    native = ((msg_id_u)g_eagl_msg_send)(obj, g_sel_init_api, 2UL);
        }
        major = 2;
    } else {
        major = 3;
    }
    if (pool && p_gles_pool_pop) p_gles_pool_pop(pool);
#else
    int32_t attrs_core[] = {
        73 /* kCGLPFAAccelerated */,
        96 /* kCGLPFAAllowOfflineRenderers */,
        99 /* kCGLPFAOpenGLProfile */, 0x3200 /* kCGLOGLPVersion_3_2_Core */,
        8  /* kCGLPFAColorSize */, 24,
        11 /* kCGLPFAAlphaSize */, 8,
        12 /* kCGLPFADepthSize */, 24,
        13 /* kCGLPFAStencilSize */, 8,
        0
    };
    int32_t attrs_legacy[] = {
        73 /* kCGLPFAAccelerated */,
        96 /* kCGLPFAAllowOfflineRenderers */,
        8  /* kCGLPFAColorSize */, 24,
        11 /* kCGLPFAAlphaSize */, 8,
        12 /* kCGLPFADepthSize */, 24,
        13 /* kCGLPFAStencilSize */, 8,
        0
    };
    void *pix = NULL;
    int32_t npix = 0;
    const int32_t *a = (major >= 3) ? attrs_core : attrs_legacy;
    if (p_CGLChoosePixelFormat(a, &pix, &npix) == 0 && pix) {
        (void)p_CGLCreateContext(pix, share ? share->native_ctx : NULL, &native);
        if (p_CGLDestroyPixelFormat) p_CGLDestroyPixelFormat(pix);
    }
#endif

    if (!native) {
        pthread_mutex_unlock(&g_gles_lock);
        return -ILX_ENOMEM;
    }

    memset(slot, 0, sizeof *slot);
    slot->used       = 1;
    slot->id         = g_next_ctx_id++;
    slot->major      = (int)major;
    slot->native_ctx = native;
    uint32_t id = slot->id;
    pthread_mutex_unlock(&g_gles_lock);
    return (int64_t)id;
}

static void gles_free_ctx_locked(ilx_gles_ctx_t *c)
{
    if (!c || !c->used) return;
#ifdef ILX_IOS
    if (c->native_ctx) ((msg_void_0)g_eagl_msg_send)(c->native_ctx, g_sel_release);
#else
    if (c->native_ctx && p_CGLDestroyContext) p_CGLDestroyContext(c->native_ctx);
#endif
    memset(c, 0, sizeof *c);
}

static void gles_free_surf_locked(ilx_gles_surf_t *s)
{
    if (!s || !s->used) return;
    if (tls_ctx && s->fbo && s->fbo_ctx_id == tls_ctx->id) {
        if (p_glDeleteFramebuffers) p_glDeleteFramebuffers(1, &s->fbo);
        if (s->color_rb && p_glDeleteRenderbuffers) p_glDeleteRenderbuffers(1, &s->color_rb);
        if (s->ds_rb && p_glDeleteRenderbuffers)    p_glDeleteRenderbuffers(1, &s->ds_rb);
    }
    if (s->x11_fd >= 0) close(s->x11_fd);
    free(s->read_buf);
    free(s->x11_buf);
    memset(s, 0, sizeof *s);
}

static int64_t gles_destroy_ctx(uint64_t id)
{
    pthread_mutex_lock(&g_gles_lock);
    ilx_gles_ctx_t *c = gles_find_ctx((uint32_t)id);
    if (!c) { pthread_mutex_unlock(&g_gles_lock); return -ILX_EINVAL; }
    /* EGL 1.5 spec 3.7.2: if ctx is current to a thread, defer actual
       destruction until it is unbound via eglMakeCurrent! (Used by Firefox glxtest.) */
    if (tls_ctx == c) {
        c->pending_destroy = 1;
        pthread_mutex_unlock(&g_gles_lock);
        return 0;
    }
    gles_free_ctx_locked(c);
    pthread_mutex_unlock(&g_gles_lock);
    return 0;
}

/* Lazily connect to X11, query real window geometry, and create GC once the
   guest has flushed XCreateWindow/XMapWindow to the X server. */
static int gles_ensure_x11_ready(ilx_gles_surf_t *s)
{
    if (!s || s->kind != 1 || !s->x11_win) return -1;
    if (s->x11_fd < 0) {
        uint32_t rid_base = 0;
        uint8_t rdepth = 24;
        int xfd = gles_x11_connect(&rid_base, NULL, &rdepth);
        if (xfd < 0) return -1;
        s->x11_fd       = xfd;
        s->x11_rid_base = rid_base;
        s->x11_depth    = rdepth ? rdepth : 24;
    }
    uint32_t gw = 0, gh = 0;
    uint8_t gd = 0;
    if (gles_x11_get_geometry(s->x11_fd, s->x11_win, &gw, &gh, &gd) != 0)
        return -1;
    if (gw > 0 && gh > 0) {
        s->w = gw;
        s->h = gh;
    }
    if (gd) s->x11_depth = gd;
    if (!s->x11_gc_ready) {
        s->x11_gc = s->x11_rid_base + (s->id & 0xFF) + 0x200;
        gles_x11_create_gc(s->x11_fd, s->x11_gc, s->x11_win);
        s->x11_gc_ready = 1;
    }
    return 0;
}

static int64_t gles_create_surf(uint64_t kind, uint64_t win, uint64_t w, uint64_t h)
{
    if (gles_ensure_loaded() != 0) return -ILX_ENOSYS;
    pthread_mutex_lock(&g_gles_lock);
    ilx_gles_surf_t *s = NULL;
    for (int i = 0; i < ILX_GLES_MAX_SURF; i++) {
        if (!g_surfs[i].used) { s = &g_surfs[i]; break; }
    }
    if (!s) { pthread_mutex_unlock(&g_gles_lock); return -ILX_ENOMEM; }

    memset(s, 0, sizeof *s);
    s->used      = 1;
    s->id        = g_next_surf_id++;
    s->kind      = (int)kind;
    s->w         = (uint32_t)(w ? w : 64);
    s->h         = (uint32_t)(h ? h : 64);
    s->x11_fd    = -1;
    s->x11_depth = 24;

    if (kind == 1 && win) {
        s->x11_win = (uint32_t)win;
        /* Opportunistic probe: if guest already flushed XCreateWindow, grab
           geometry now; otherwise gles_ensure_x11_ready() retries on SwapBuffers. */
        (void)gles_ensure_x11_ready(s);
    }

    uint32_t id = s->id;
    pthread_mutex_unlock(&g_gles_lock);
    return (int64_t)id;
}

static int64_t gles_destroy_surf(uint64_t id)
{
    pthread_mutex_lock(&g_gles_lock);
    ilx_gles_surf_t *s = gles_find_surf((uint32_t)id);
    if (!s) { pthread_mutex_unlock(&g_gles_lock); return -ILX_EINVAL; }
    if (tls_draw == s || tls_read == s) {
        s->pending_destroy = 1;
        pthread_mutex_unlock(&g_gles_lock);
        return 0;
    }
    gles_free_surf_locked(s);
    pthread_mutex_unlock(&g_gles_lock);
    return 0;
}

static int64_t gles_make_current(uint64_t ctx_id, uint64_t draw_id, uint64_t read_id)
{
    if (gles_ensure_loaded() != 0) return -ILX_ENOSYS;
    ilx_gles_ctx_t  *prev_ctx  = tls_ctx;
    ilx_gles_surf_t *prev_draw = tls_draw;
    ilx_gles_surf_t *prev_read = tls_read;

    if (ctx_id == 0) {
#ifdef ILX_IOS
        ((msg_bool_id)g_eagl_msg_send)(g_cls_eagl_ctx, g_sel_set_cur, NULL);
#else
        if (p_CGLSetCurrentContext) p_CGLSetCurrentContext(NULL);
#endif
        tls_ctx = NULL;
        tls_draw = NULL;
        tls_read = NULL;
        tls_user_draw_fbo = 0;
        tls_user_read_fbo = 0;
        pthread_mutex_lock(&g_gles_lock);
        if (prev_draw && prev_draw->pending_destroy) gles_free_surf_locked(prev_draw);
        if (prev_read && prev_read != prev_draw && prev_read->pending_destroy) gles_free_surf_locked(prev_read);
        if (prev_ctx && prev_ctx->pending_destroy) gles_free_ctx_locked(prev_ctx);
        pthread_mutex_unlock(&g_gles_lock);
        return 0;
    }

    pthread_mutex_lock(&g_gles_lock);
    ilx_gles_ctx_t  *c  = gles_find_ctx((uint32_t)ctx_id);
    ilx_gles_surf_t *ds = draw_id ? gles_find_surf((uint32_t)draw_id) : NULL;
    ilx_gles_surf_t *rs = read_id ? gles_find_surf((uint32_t)read_id) : ds;
    pthread_mutex_unlock(&g_gles_lock);
    if (!c) return -ILX_EINVAL;

#ifdef ILX_IOS
    unsigned char ok = ((msg_bool_id)g_eagl_msg_send)(g_cls_eagl_ctx, g_sel_set_cur, c->native_ctx);
    if (!ok) return -EIO;
#else
    if (p_CGLSetCurrentContext(c->native_ctx) != 0) return -EIO;
    if (c->major >= 3 && !c->default_vao && p_glGenVertexArrays && p_glBindVertexArray) {
        p_glGenVertexArrays(1, &c->default_vao);
        p_glBindVertexArray(c->default_vao);
    }
    tls_user_vao = 0;
#endif

    tls_ctx  = c;
    tls_draw = ds;
    tls_read = rs;
    tls_user_draw_fbo = 0;
    tls_user_read_fbo = 0;

    if ((prev_draw && prev_draw != ds && prev_draw != rs && prev_draw->pending_destroy) ||
        (prev_read && prev_read != ds && prev_read != rs && prev_read->pending_destroy) ||
        (prev_ctx && prev_ctx != c && prev_ctx->pending_destroy)) {
        pthread_mutex_lock(&g_gles_lock);
        if (prev_draw && prev_draw != ds && prev_draw != rs && prev_draw->pending_destroy)
            gles_free_surf_locked(prev_draw);
        if (prev_read && prev_read != prev_draw && prev_read != ds && prev_read != rs && prev_read->pending_destroy)
            gles_free_surf_locked(prev_read);
        if (prev_ctx && prev_ctx != c && prev_ctx->pending_destroy)
            gles_free_ctx_locked(prev_ctx);
        pthread_mutex_unlock(&g_gles_lock);
    }

    if (ds) {
        if (ds->kind == 1 && ds->x11_win)
            (void)gles_ensure_x11_ready(ds);
        gles_ensure_surf_fbo(ds, c);
    }
    if (rs && rs != ds) {
        gles_ensure_surf_fbo(rs, c);
    }

    if (ds && rs && ds != rs) {
        p_glBindFramebuffer(GL_DRAW_FRAMEBUFFER_T, ds->fbo);
        p_glBindFramebuffer(GL_READ_FRAMEBUFFER_T, rs->fbo);
    } else if (ds) {
        p_glBindFramebuffer(GL_FRAMEBUFFER_T, ds->fbo);
    }

    if (ds && !ds->viewport_set) {
        if (p_glViewport) p_glViewport(0, 0, (GLsizei_t)ds->fbo_w, (GLsizei_t)ds->fbo_h);
        if (p_glScissor)  p_glScissor(0, 0, (GLsizei_t)ds->fbo_w, (GLsizei_t)ds->fbo_h);
        ds->viewport_set = 1;
    }
    return 0;
}

static int64_t gles_swap_buffers(uint64_t surf_id)
{
    if (!tls_ctx) return -ILX_EINVAL;
    pthread_mutex_lock(&g_gles_lock);
    ilx_gles_surf_t *s = gles_find_surf((uint32_t)surf_id);
    pthread_mutex_unlock(&g_gles_lock);
    if (!s) return -ILX_EINVAL;

    if (s->kind != 1 || !s->x11_win || !s->fbo) {
        if (p_glFlush) p_glFlush();
        return 0;
    }
    if (!s->x11_gc_ready && gles_ensure_x11_ready(s) != 0) {
        if (p_glFlush) p_glFlush();
        return 0;
    }

    uint32_t w = s->fbo_w;
    uint32_t h = s->fbo_h;
    if (w == 0 || h == 0) return 0;

    size_t row_bytes = (size_t)w * 4;
    size_t total = row_bytes * (size_t)h;
    if (s->read_cap < total) {
        uint8_t *nb = (uint8_t *)realloc(s->read_buf, total);
        if (!nb) return -ILX_ENOMEM;
        s->read_buf = nb;
        s->read_cap = total;
    }
    if (s->x11_cap < total) {
        uint8_t *nb = (uint8_t *)realloc(s->x11_buf, total);
        if (!nb) return -ILX_ENOMEM;
        s->x11_buf = nb;
        s->x11_cap = total;
    }

    /* Save framebuffer, PBO & pixel pack state, read pixels from surface FBO. */
    GLenum_t fb_tgt   = (tls_ctx->major >= 3) ? GL_READ_FRAMEBUFFER_T : GL_FRAMEBUFFER_T;
    GLenum_t fb_qname = (tls_ctx->major >= 3) ? GL_READ_FRAMEBUFFER_BINDING_T : GL_FRAMEBUFFER_BINDING_T;
    GLint_t prev_read_fbo = 0, prev_pack_align = 4, prev_pack_rowlen = 0, prev_pbo = 0;
    if (p_glGetIntegerv) {
        p_glGetIntegerv(fb_qname, &prev_read_fbo);
        p_glGetIntegerv(GL_PACK_ALIGNMENT_T, &prev_pack_align);
        if (tls_ctx->major >= 3) {
            p_glGetIntegerv(GL_PACK_ROW_LENGTH_T, &prev_pack_rowlen);
            p_glGetIntegerv(GL_PIXEL_PACK_BUFFER_BINDING_T, &prev_pbo);
        }
    }

    if (prev_pbo && p_glBindBuffer) p_glBindBuffer(GL_PIXEL_PACK_BUFFER_T, 0);
    p_glBindFramebuffer(fb_tgt, s->fbo);
    if (p_glPixelStorei) {
        p_glPixelStorei(GL_PACK_ALIGNMENT_T, 4);
        if (tls_ctx->major >= 3) p_glPixelStorei(GL_PACK_ROW_LENGTH_T, 0);
    }
    if (p_glFinish) p_glFinish();
    p_glReadPixels(0, 0, (GLsizei_t)w, (GLsizei_t)h, GL_RGBA_T, GL_UNSIGNED_BYTE_T, s->read_buf);

    /* Restore guest GL state cleanly. */
    if (p_glPixelStorei) {
        p_glPixelStorei(GL_PACK_ALIGNMENT_T, prev_pack_align);
        if (tls_ctx->major >= 3) p_glPixelStorei(GL_PACK_ROW_LENGTH_T, prev_pack_rowlen);
    }
    if (prev_pbo && p_glBindBuffer) p_glBindBuffer(GL_PIXEL_PACK_BUFFER_T, (GLuint_t)prev_pbo);
    p_glBindFramebuffer(fb_tgt, (GLuint_t)prev_read_fbo);

    /* Single-pass bottom-to-top vertical flip + RGBA -> BGRA (X11 ZPixmap). */
    for (uint32_t y = 0; y < h; y++) {
        const uint8_t *src = s->read_buf + (size_t)(h - 1 - y) * row_bytes;
        uint8_t       *dst = s->x11_buf  + (size_t)y * row_bytes;
        for (size_t x = 0; x < row_bytes; x += 4) {
            dst[x + 0] = src[x + 2];
            dst[x + 1] = src[x + 1];
            dst[x + 2] = src[x + 0];
            dst[x + 3] = 0xff;
        }
    }

    gles_x11_put_bgra(s->x11_fd, s->x11_win, s->x11_gc, s->x11_depth, w, h, s->x11_buf);

    /* Periodically check if X11 window resized; update backing FBO for next frame. */
    if ((s->frame_cnt++ & 7u) == 0u) {
        uint32_t gw = 0, gh = 0;
        uint8_t gd = 0;
        if (gles_x11_get_geometry(s->x11_fd, s->x11_win, &gw, &gh, &gd) == 0 && gw > 0 && gh > 0) {
            if (gd) s->x11_depth = gd;
            if (gw != s->fbo_w || gh != s->fbo_h) {
                s->w = gw;
                s->h = gh;
                GLint_t prev_draw_fbo = 0;
                if (p_glGetIntegerv) p_glGetIntegerv(GL_FRAMEBUFFER_BINDING_T, &prev_draw_fbo);
                gles_ensure_surf_fbo(s, tls_ctx);
                p_glBindFramebuffer(GL_DRAW_FRAMEBUFFER_T, (GLuint_t)prev_draw_fbo);
                p_glBindFramebuffer(GL_READ_FRAMEBUFFER_T, (GLuint_t)prev_read_fbo);
            }
        }
    }
    return 0;
}

static int64_t gles_query_surf(uint64_t surf_id, uint64_t out_w_ptr, uint64_t out_h_ptr)
{
    pthread_mutex_lock(&g_gles_lock);
    ilx_gles_surf_t *s = gles_find_surf((uint32_t)surf_id);
    pthread_mutex_unlock(&g_gles_lock);
    if (!s) return -ILX_EINVAL;

    if (s->kind == 1 && s->x11_win)
        (void)gles_ensure_x11_ready(s);
    if (out_w_ptr) *(uint32_t *)(uintptr_t)out_w_ptr = s->w;
    if (out_h_ptr) *(uint32_t *)(uintptr_t)out_h_ptr = s->h;
    return 0;
}

static int64_t gles_x11_info(uint64_t out_vis_ptr, uint64_t out_depth_ptr)
{
    uint32_t vis = 0;
    uint8_t depth = 24;
    int fd = gles_x11_connect(NULL, &vis, &depth);
    if (fd >= 0) close(fd);
    if (out_vis_ptr)   *(uint32_t *)(uintptr_t)out_vis_ptr   = vis;
    if (out_depth_ptr) *(uint32_t *)(uintptr_t)out_depth_ptr = depth;
    return (fd >= 0) ? 0 : -ILX_ENOENT;
}

/* ---- Hostcall Dispatcher ---- */
static int64_t hc_gles_dispatch(uint64_t op, uint64_t a0, uint64_t a1,
                                uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5)
{
    (void)a4; (void)a5;
    switch (op) {
    case ILX_HC_GLES_INFO:
        return (gles_ensure_loaded() == 0) ? 1 : 0;
    case ILX_HC_GLES_GET_PROC: {
        void *fn = gles_get_proc((const char *)(uintptr_t)a0);
        return (int64_t)(uintptr_t)fn;
    }
    case ILX_HC_GLES_CREATE_CTX:
        return gles_create_ctx(a0, a1);
    case ILX_HC_GLES_DESTROY_CTX:
        return gles_destroy_ctx(a0);
    case ILX_HC_GLES_CREATE_SURF:
        return gles_create_surf(a0, a1, a2, a3);
    case ILX_HC_GLES_DESTROY_SURF:
        return gles_destroy_surf(a0);
    case ILX_HC_GLES_MAKE_CURRENT:
        return gles_make_current(a0, a1, a2);
    case ILX_HC_GLES_SWAP_BUFFERS:
        return gles_swap_buffers(a0);
    case ILX_HC_GLES_QUERY_SURF:
        return gles_query_surf(a0, a1, a2);
    case ILX_HC_GLES_X11_INFO:
        return gles_x11_info(a0, a1);
    default:
        return -ILX_ENOSYS;
    }
}

void ilx_mod_gles_init(void)
{
    ilx_hostcall_register(ILX_HC_MOD_GLES, "gles", hc_gles_dispatch);
}

#endif /* ILX_MOD_GLES */

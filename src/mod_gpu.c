/*
 * mod_gpu.c - Apple Metal GPU compute & device-info module for ilinux.
 *
 * Pure C (uses dlopen on Metal.framework + libobjc.A.dylib and typed
 * objc_msgSend calls -- zero Objective-C compiler or link-time framework
 * dependencies, portable across macOS arm64 and iOS/iPadOS).
 *
 * Supports:
 *   - ILX_HC_GPU_INFO:    queries host GPU name, unified memory, working set,
 *                         max threads/group, and optional MoltenVK availability.
 *   - ILX_HC_GPU_COMPUTE: compiles (and caches) a Metal Shading Language (MSL)
 *                         compute kernel, binds up to 8 guest buffers (using
 *                         Apple Silicon true zero-copy unified memory via
 *                         newBufferWithBytesNoCopy when 16KB-aligned!),
 *                         dispatches a 1D or 2D compute grid on the GPU, and
 *                         reports pure GPU execution time in nanoseconds.
 */
#ifdef ILX_MOD_GPU

#include "ilx.h"
#include "hostcall.h"

#include <dlfcn.h>
#include <sys/sysctl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/uio.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <mach-o/dyld.h>
#include <mach/mach_time.h>
#include <pthread.h>

extern int ilx_net_sa_to_dw(const void *lxp, int lxlen, void *dwp, int *dwlen);

typedef void *ilx_id;
typedef void *ilx_sel;

typedef struct {
    uint64_t width;
    uint64_t height;
    uint64_t depth;
} ilx_mtl_size;

typedef ilx_id  (*fn_mtl_create_dev)(void);
typedef ilx_id  (*fn_objc_get_class)(const char *);
typedef ilx_sel (*fn_sel_register)(const char *);
typedef void *  (*fn_pool_push)(void);
typedef void    (*fn_pool_pop)(void *);

static int               g_gpu_state;     /* 0=uninit, 1=ready, -1=unavail */
static ilx_id            g_dev;
static ilx_id            g_queue;
static ilx_id            g_cls_nsstring;
static void             *g_msg_send;
static fn_objc_get_class p_objc_getClass;
static fn_sel_register   p_sel_registerName;
static fn_pool_push      p_pool_push;
static fn_pool_pop       p_pool_pop;
static uint32_t          g_has_moltenvk;

/* ---- Vulkan ICD (MoltenVK / KosmicKrisp) universal thunk state ---- */
#ifdef __aarch64__
static pthread_mutex_t g_vk_lock = PTHREAD_MUTEX_INITIALIZER;
typedef void *(*fn_vk_gipa)(void *inst, const char *name);
typedef void *(*fn_vk_gdpa)(void *dev, const char *name);
typedef int32_t (*fn_vk_negotiate)(uint32_t *ver);
typedef int32_t (*fn_vk_create_inst)(const void *ci, const void *alloc, void *out);
typedef void    (*fn_vk_destroy_inst)(void *inst, const void *alloc);
typedef int32_t (*fn_vk_create_dev)(void *pdev, const void *ci, const void *alloc, void *out);
typedef void    (*fn_vk_destroy_dev)(void *dev, const void *alloc);

static int               g_vk_state;  /* 0=uninit, 1=loaded, -1=unavail */
static fn_vk_negotiate   p_vk_negotiate;
static fn_vk_gipa        p_vk_gipa;
static fn_vk_gdpa        p_vk_gdpa;
static fn_vk_gipa        p_vk_pdev_gipa;
static fn_vk_create_inst p_vk_create_inst;
static fn_vk_destroy_inst p_vk_destroy_inst;
static fn_vk_create_dev  p_vk_create_dev;
static fn_vk_destroy_dev p_vk_destroy_dev;

static inline void *vk_wrap_fn(void *host_fn)
{
    return ilx_hc_wrap_fn(host_fn);
}

static void *vk_open_host_icd(void)
{
    const char *env = getenv("ILX_VULKAN_ICD");
    if (env && env[0]) {
        void *h = dlopen(env, RTLD_LAZY);
        if (h) return h;
    }
    char exe[2048], rp[2048], cand[2048];
    uint32_t esz = sizeof exe;
    if (_NSGetExecutablePath(exe, &esz) == 0) {
        const char *p = realpath(exe, rp) ? rp : exe;
        char dir[2048];
        snprintf(dir, sizeof dir, "%s", p);
        char *sl = strrchr(dir, '/');
        if (sl) *sl = 0;
        static const char *const rels[] = {
            "Frameworks/MoltenVK.framework/MoltenVK",
            "../Frameworks/MoltenVK.framework/MoltenVK",
            "MoltenVK.framework/MoltenVK",
            "libMoltenVK.dylib",
            "../../moltenvk/libMoltenVK.dylib",
            "../moltenvk/libMoltenVK.dylib",
            "moltenvk/libMoltenVK.dylib",
            "../../kosmickrisp/libvulkan_kosmickrisp.dylib",
        };
        for (size_t i = 0; i < sizeof rels / sizeof rels[0]; i++) {
            snprintf(cand, sizeof cand, "%s/%s", dir, rels[i]);
            void *h = dlopen(cand, RTLD_LAZY);
            if (h) return h;
        }
    }
    static const char *const sys_paths[] = {
        "@executable_path/Frameworks/MoltenVK.framework/MoltenVK",
        "@rpath/MoltenVK.framework/MoltenVK",
        "/opt/homebrew/lib/libMoltenVK.dylib",
        "/usr/local/lib/libMoltenVK.dylib",
        "libMoltenVK.dylib",
        "/opt/homebrew/lib/libvulkan_kosmickrisp.dylib",
    };
    for (size_t i = 0; i < sizeof sys_paths / sizeof sys_paths[0]; i++) {
        void *h = dlopen(sys_paths[i], RTLD_LAZY);
        if (h) return h;
    }
    return NULL;
}

static int vk_ensure_loaded(void)
{
    if (g_vk_state) return g_vk_state > 0 ? 0 : -1;
    void *h = vk_open_host_icd();
    if (!h) { g_vk_state = -1; return -1; }
    p_vk_negotiate = (fn_vk_negotiate)dlsym(h, "vk_icdNegotiateLoaderICDInterfaceVersion");
    p_vk_gipa      = (fn_vk_gipa)dlsym(h, "vk_icdGetInstanceProcAddr");
    if (!p_vk_gipa) p_vk_gipa = (fn_vk_gipa)dlsym(h, "vkGetInstanceProcAddr");
    p_vk_gdpa      = (fn_vk_gdpa)dlsym(h, "vkGetDeviceProcAddr");
    p_vk_pdev_gipa = (fn_vk_gipa)dlsym(h, "vk_icdGetPhysicalDeviceProcAddr");
    if (!p_vk_gipa) { g_vk_state = -1; return -1; }
    p_vk_create_inst  = (fn_vk_create_inst)p_vk_gipa(NULL, "vkCreateInstance");
    g_has_moltenvk = 1;
    g_vk_state = 1;
    return 0;
}

static void *vk_resolve_gipa(void *inst, const char *name);
static void *vk_resolve_gdpa(void *dev, const char *name);

/* Host-side wrappers that strip guest pAllocator callbacks (NULL is spec-legal),
   filter incompatible MoltenVK extensions (VK_EXT_host_image_copy on all Metal
   GPUs + VK_EXT_extended_dynamic_state* on iOS < 17), and bridge Linux X11 WSI
   (VK_KHR_xcb_surface / VK_KHR_xlib_surface + VK_KHR_swapchain) onto MoltenVK's
   VK_EXT_headless_surface + direct X11 PutImage presentation! */
typedef int32_t (*fn_vk_enum_inst_ext)(const char *layer, uint32_t *count, void *props);
typedef int32_t (*fn_vk_enum_dev_ext)(void *pdev, const char *layer, uint32_t *count, void *props);
typedef void    (*fn_vk_get_pdev_props)(void *pdev, void *props);
typedef void    (*fn_vk_get_pdev_props2)(void *pdev, void *props2);
typedef void    (*fn_vk_get_pdev_feats2)(void *pdev, void *feats2);
typedef void    (*fn_vk_get_pdev_mem_props)(void *pdev, void *mp);
typedef int32_t (*fn_vk_create_headless)(void *inst, const void *ci, const void *alloc, uint64_t *out);
typedef void    (*fn_vk_destroy_surface)(void *inst, uint64_t surf, const void *alloc);
typedef int32_t (*fn_vk_get_surf_caps)(void *pdev, uint64_t surf, void *caps);
typedef int32_t (*fn_vk_get_surf_caps2)(void *pdev, const void *info, void *caps2);
typedef int32_t (*fn_vk_get_surf_supp)(void *pdev, uint32_t qfi, uint64_t surf, uint32_t *supp);
typedef int32_t (*fn_vk_get_surf_pmodes)(void *pdev, uint64_t surf, uint32_t *cnt, uint32_t *modes);
typedef int32_t (*fn_vk_create_sc)(void *dev, const void *ci, const void *alloc, uint64_t *out);
typedef void    (*fn_vk_destroy_sc)(void *dev, uint64_t sc, const void *alloc);
typedef int32_t (*fn_vk_get_sc_imgs)(void *dev, uint64_t sc, uint32_t *cnt, uint64_t *imgs);
typedef int32_t (*fn_vk_queue_present)(void *queue, const void *pi);
typedef int32_t (*fn_vk_create_buf)(void *dev, const void *ci, const void *alloc, uint64_t *out);
typedef void    (*fn_vk_destroy_buf)(void *dev, uint64_t buf, const void *alloc);
typedef void    (*fn_vk_get_buf_mr)(void *dev, uint64_t buf, void *mr);
typedef int32_t (*fn_vk_alloc_mem)(void *dev, const void *ai, const void *alloc, uint64_t *out);
typedef void    (*fn_vk_free_mem)(void *dev, uint64_t mem, const void *alloc);
typedef int32_t (*fn_vk_bind_buf_mem)(void *dev, uint64_t buf, uint64_t mem, uint64_t off);
typedef int32_t (*fn_vk_map_mem)(void *dev, uint64_t mem, uint64_t off, uint64_t sz, uint32_t fl, void **pp);
typedef void    (*fn_vk_unmap_mem)(void *dev, uint64_t mem);
typedef int32_t (*fn_vk_create_cpool)(void *dev, const void *ci, const void *alloc, uint64_t *out);
typedef void    (*fn_vk_destroy_cpool)(void *dev, uint64_t cp, const void *alloc);
typedef int32_t (*fn_vk_alloc_cbuf)(void *dev, const void *ai, void **out);
typedef int32_t (*fn_vk_begin_cbuf)(void *cb, const void *bi);
typedef int32_t (*fn_vk_end_cbuf)(void *cb);
typedef void    (*fn_vk_cmd_barrier)(void *cb, uint32_t srcS, uint32_t dstS, uint32_t dep,
                                     uint32_t mc, const void *m, uint32_t bc, const void *b,
                                     uint32_t ic, const void *im);
typedef void    (*fn_vk_cmd_copy_i2b)(void *cb, uint64_t img, uint32_t layout, uint64_t buf,
                                      uint32_t cnt, const void *regions);
typedef int32_t (*fn_vk_create_fence)(void *dev, const void *ci, const void *alloc, uint64_t *out);
typedef void    (*fn_vk_destroy_fence)(void *dev, uint64_t f, const void *alloc);
typedef int32_t (*fn_vk_reset_fences)(void *dev, uint32_t cnt, const uint64_t *f);
typedef int32_t (*fn_vk_wait_fences)(void *dev, uint32_t cnt, const uint64_t *f, uint32_t all, uint64_t to);
typedef int32_t (*fn_vk_queue_submit)(void *q, uint32_t cnt, const void *sub, uint64_t fence);

static fn_vk_enum_inst_ext      p_vk_enum_inst_ext;
static fn_vk_enum_dev_ext       p_vk_enum_dev_ext;
static fn_vk_get_pdev_props     p_vk_get_pdev_props;
static fn_vk_get_pdev_props2    p_vk_get_pdev_props2;
static fn_vk_get_pdev_feats2    p_vk_get_pdev_feats2;
static fn_vk_get_pdev_mem_props p_vk_get_pdev_mem_props;
static fn_vk_create_headless    p_vk_create_headless;
static fn_vk_destroy_surface    p_vk_destroy_surface;
static fn_vk_get_surf_caps      p_vk_get_surf_caps;
static fn_vk_get_surf_caps2     p_vk_get_surf_caps2;
static fn_vk_get_surf_supp      p_vk_get_surf_supp;
static fn_vk_get_surf_pmodes    p_vk_get_surf_pmodes;
static fn_vk_create_sc          p_vk_create_sc;
static fn_vk_destroy_sc         p_vk_destroy_sc;
static fn_vk_get_sc_imgs        p_vk_get_sc_imgs;
static fn_vk_queue_present      p_vk_queue_present;

/* ---- Minimal host-side X11 wire-protocol client for WSI PutImage ---- */
static ssize_t x11_write_all(int fd, const void *buf, size_t n)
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

static ssize_t x11_read_all(int fd, void *buf, size_t n)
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

static int x11_connect(uint32_t *rid_base_out)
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
    if (x11_write_all(fd, setup, sizeof setup) < 0) { close(fd); return -1; }
    uint8_t rhdr[8];
    if (x11_read_all(fd, rhdr, 8) < 0 || rhdr[0] != 1) { close(fd); return -1; }
    uint16_t extra_words = (uint16_t)(rhdr[6] | ((uint16_t)rhdr[7] << 8));
    size_t extra_bytes = (size_t)extra_words * 4;
    uint8_t *body = (uint8_t *)malloc(extra_bytes ? extra_bytes : 4);
    if (!body) { close(fd); return -1; }
    if (extra_bytes > 0 && x11_read_all(fd, body, extra_bytes) < 0) {
        free(body); close(fd); return -1;
    }
    if (rid_base_out && extra_bytes >= 8) {
        uint32_t base = 0;
        memcpy(&base, body + 4, 4);
        *rid_base_out = base;
    }
    free(body);
    return fd;
}

static int x11_get_geometry(int fd, uint32_t win, uint32_t *w, uint32_t *h, uint8_t *depth)
{
    if (fd < 0 || !win) return -1;
    uint8_t req[8];
    req[0] = 14; req[1] = 0; req[2] = 2; req[3] = 0;
    memcpy(req + 4, &win, 4);
    if (x11_write_all(fd, req, 8) < 0) return -1;
    for (int tries = 0; tries < 16; tries++) {
        uint8_t rep[32];
        if (x11_read_all(fd, rep, 32) < 0) return -1;
        if (rep[0] == 0) return -1; /* X11 Error */
        if (rep[0] == 1) {          /* X11 Reply */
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

static void x11_create_gc(int fd, uint32_t gc_id, uint32_t win)
{
    if (fd < 0 || !win) return;
    uint8_t req[16];
    memset(req, 0, sizeof req);
    req[0] = 55; req[1] = 0; req[2] = 4; req[3] = 0;
    memcpy(req + 4, &gc_id, 4);
    memcpy(req + 8, &win, 4);
    (void)x11_write_all(fd, req, sizeof req);
}

static void x11_put_image(int fd, uint32_t win, uint32_t gc_id, uint8_t depth,
                          uint32_t w, uint32_t h, const uint8_t *px, int swap_rb)
{
    if (fd < 0 || !win || !px || w == 0 || h == 0) return;
    size_t row_bytes = (size_t)w * 4;
    uint32_t max_rows = (uint32_t)(56000 / (row_bytes ? row_bytes : 1));
    if (max_rows < 1) max_rows = 1;
    if (max_rows > h) max_rows = h;
    uint8_t *swp = swap_rb ? (uint8_t *)malloc((size_t)max_rows * row_bytes) : NULL;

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

        const uint8_t *src = px + (size_t)y * row_bytes;
        if (swap_rb && swp) {
            for (size_t i = 0; i < chunk; i += 4) {
                swp[i + 0] = src[i + 2];
                swp[i + 1] = src[i + 1];
                swp[i + 2] = src[i + 0];
                swp[i + 3] = 0xff;
            }
            src = swp;
        }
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
            if (r <= 0) { free(swp); return; }
            done += (size_t)r;
        }
    }
    free(swp);
}

/* ---- X11 Surface / Swapchain Tracking Tables ---- */
#define ILX_X11_MAX_SURF 32
#define ILX_X11_MAX_SC   32
#define ILX_X11_MAX_DEV  16

typedef struct {
    void *dev;
    void *pdev;
    fn_vk_create_buf    create_buf;
    fn_vk_destroy_buf   destroy_buf;
    fn_vk_get_buf_mr    get_buf_mr;
    fn_vk_alloc_mem     alloc_mem;
    fn_vk_free_mem      free_mem;
    fn_vk_bind_buf_mem  bind_buf_mem;
    fn_vk_map_mem       map_mem;
    fn_vk_unmap_mem     unmap_mem;
    fn_vk_create_cpool  create_cpool;
    fn_vk_destroy_cpool destroy_cpool;
    fn_vk_alloc_cbuf    alloc_cbuf;
    fn_vk_begin_cbuf    begin_cbuf;
    fn_vk_end_cbuf      end_cbuf;
    fn_vk_cmd_barrier   cmd_barrier;
    fn_vk_cmd_copy_i2b  cmd_copy_i2b;
    fn_vk_create_fence  create_fence;
    fn_vk_destroy_fence destroy_fence;
    fn_vk_reset_fences  reset_fences;
    fn_vk_wait_fences   wait_fences;
    fn_vk_queue_submit  queue_submit;
} ilx_vk_dev_t;

typedef struct {
    uint64_t surf;
    uint32_t win;
    int      x11_fd;
    uint32_t gc_id;
    uint8_t  depth;
    uint32_t w;
    uint32_t h;
} ilx_x11_surf_t;

typedef struct {
    uint64_t sc;
    uint64_t surf;
    void    *dev;
    uint32_t w;
    uint32_t h;
    uint32_t fmt;
    uint32_t nimgs;
    uint64_t imgs[16];
    uint64_t buf;
    uint64_t mem;
    void    *mapped;
    uint64_t cpool;
    void    *cbuf;
    uint64_t fence;
} ilx_x11_sc_t;

static ilx_vk_dev_t   g_vk_devs[ILX_X11_MAX_DEV];
static ilx_x11_surf_t g_x11_surfs[ILX_X11_MAX_SURF];
static ilx_x11_sc_t   g_x11_scs[ILX_X11_MAX_SC];

static ilx_vk_dev_t *vk_dev_find(void *dev)
{
    for (int i = 0; i < ILX_X11_MAX_DEV; i++)
        if (g_vk_devs[i].dev == dev) return &g_vk_devs[i];
    return NULL;
}

static ilx_x11_surf_t *x11_surf_find(uint64_t surf)
{
    if (!surf) return NULL;
    for (int i = 0; i < ILX_X11_MAX_SURF; i++)
        if (g_x11_surfs[i].surf == surf) return &g_x11_surfs[i];
    return NULL;
}

static ilx_x11_sc_t *x11_sc_find(uint64_t sc)
{
    if (!sc) return NULL;
    for (int i = 0; i < ILX_X11_MAX_SC; i++)
        if (g_x11_scs[i].sc == sc) return &g_x11_scs[i];
    return NULL;
}

/* iOS < 17.0 lacks Metal's setVertexBuffer:offset:attributeStride:atIndex:, so
   MoltenVK fails vkCreateGraphicsPipelines with VK_ERROR_FEATURE_NOT_PRESENT if
   Mesa Zink enables VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE (Vulkan 1.3 core
   or VK_EXT_extended_dynamic_state). On iOS < 17 (or ILX_VK_CAP_12=1), cap
   reported apiVersion to 1.2 and hide VK_EXT_extended_dynamic_state* so Zink uses
   static vertex input strides, which work natively on iOS 16 Metal 3! */
static int vk_need_pre17_filter(void)
{
    static int cached = -1;
    if (cached >= 0) return cached;
    if (getenv("ILX_VK_CAP_12")) { cached = 1; return 1; }
#ifdef ILX_IOS
    char ver[64] = {0};
    size_t sz = sizeof ver - 1;
    if (sysctlbyname("kern.osproductversion", ver, &sz, NULL, 0) == 0 && ver[0]) {
        cached = (atoi(ver) < 17) ? 1 : 0;
        return cached;
    }
#endif
    cached = 0;
    return 0;
}

static int vk_ext_blocked(const char *name)
{
    /* Metal forbids MTLStorageModeShared on depth textures (D32_SFLOAT), so
       MoltenVK returns memoryTypeBits=0 when Zink sets HOST_TRANSFER_BIT_EXT
       via VK_EXT_host_image_copy -> GL_OUT_OF_MEMORY in Resizing framebuffer. */
    if (strcmp(name, "VK_EXT_host_image_copy") == 0)
        return 1;
    if (!vk_need_pre17_filter())
        return 0;
    return strcmp(name, "VK_EXT_extended_dynamic_state") == 0 ||
           strcmp(name, "VK_EXT_extended_dynamic_state2") == 0 ||
           strcmp(name, "VK_EXT_extended_dynamic_state3") == 0 ||
           strcmp(name, "VK_EXT_vertex_input_dynamic_state") == 0;
}

static int32_t host_vkEnumerateInstanceExtensionProperties(const char *layer,
                                                         uint32_t *pCount, void *pProps)
{
    if (!p_vk_enum_inst_ext && p_vk_gipa)
        p_vk_enum_inst_ext = (fn_vk_enum_inst_ext)p_vk_gipa(NULL, "vkEnumerateInstanceExtensionProperties");
    if (!p_vk_enum_inst_ext) return -3;
    if (layer != NULL) return p_vk_enum_inst_ext(layer, pCount, pProps);

    uint32_t total = 0;
    int32_t rc = p_vk_enum_inst_ext(NULL, &total, NULL);
    if (rc != 0) { if (pCount) *pCount = 0; return rc; }

    const size_t ESZ = 260;
    unsigned char *all = (unsigned char *)calloc((size_t)(total + 2), ESZ);
    if (!all) return -1;
    rc = p_vk_enum_inst_ext(NULL, &total, all);
    if (rc != 0 && rc != 5) { free(all); return rc; }

    int has_xcb = 0;
    for (uint32_t i = 0; i < total; i++) {
        const char *en = (const char *)(all + (size_t)i * ESZ);
        if (strcmp(en, "VK_KHR_xcb_surface") == 0) has_xcb = 1;
    }
    uint32_t out_n = total;
    if (!has_xcb) {
        strcpy((char *)(all + (size_t)out_n * ESZ), "VK_KHR_xcb_surface");
        uint32_t v = 6; memcpy(all + (size_t)out_n * ESZ + 256, &v, 4);
        out_n++;
    }
    /* Note: do not advertise VK_KHR_xlib_surface by default because upstream
       vulkaninfo calls XCreateWindow(XGetVisualInfo[0], valuemask=0) which
       triggers BadMatch on TigerVNC Xvnc; VK_KHR_xcb_surface uses root_visual
       and works cleanly for vulkaninfo, Mesa Zink, vkcube, and SDL2. */
    if (!pProps) { if (pCount) *pCount = out_n; free(all); return 0; }
    uint32_t cap = pCount ? *pCount : 0;
    uint32_t n = cap < out_n ? cap : out_n;
    if (n > 0) memcpy(pProps, all, (size_t)n * ESZ);
    if (pCount) *pCount = n;
    free(all);
    return (n < out_n) ? 5 : 0;
}

static int32_t host_vkEnumerateDeviceExtensionProperties(void *pdev, const char *layer,
                                                       uint32_t *pCount, void *pProps)
{
    if (!p_vk_enum_dev_ext) return -3;
    if (layer != NULL)
        return p_vk_enum_dev_ext(pdev, layer, pCount, pProps);

    uint32_t total = 0;
    int32_t rc = p_vk_enum_dev_ext(pdev, NULL, &total, NULL);
    if (rc != 0 || total == 0) { if (pCount) *pCount = 0; return rc; }

    /* VkExtensionProperties = { char extensionName[256]; uint32_t specVersion; } (260 bytes) */
    const size_t ESZ = 260;
    unsigned char *all = (unsigned char *)malloc((size_t)total * ESZ);
    if (!all) return -1; /* VK_ERROR_OUT_OF_HOST_MEMORY */
    rc = p_vk_enum_dev_ext(pdev, NULL, &total, all);
    if (rc != 0 && rc != 5 /* VK_INCOMPLETE */) { free(all); return rc; }

    uint32_t kept = 0;
    for (uint32_t i = 0; i < total; i++) {
        const char *ename = (const char *)(all + (size_t)i * ESZ);
        if (!vk_ext_blocked(ename)) {
            if (kept != i) memcpy(all + (size_t)kept * ESZ, all + (size_t)i * ESZ, ESZ);
            kept++;
        }
    }
    if (!pProps) {
        if (pCount) *pCount = kept;
        free(all);
        return 0;
    }
    uint32_t cap = pCount ? *pCount : 0;
    uint32_t n = cap < kept ? cap : kept;
    if (n > 0) memcpy(pProps, all, (size_t)n * ESZ);
    if (pCount) *pCount = n;
    free(all);
    return (n < kept) ? 5 /* VK_INCOMPLETE */ : 0;
}

static void vk_cap_api_12(uint32_t *api_ver)
{
    uint32_t v13 = (1U << 22) | (3U << 12);
    uint32_t v12 = (1U << 22) | (2U << 12) | 296U;
    if (*api_ver >= v13) *api_ver = v12;
}

static void host_vkGetPhysicalDeviceProperties(void *pdev, void *pProps)
{
    if (!p_vk_get_pdev_props) return;
    p_vk_get_pdev_props(pdev, pProps);
    if (pProps && vk_need_pre17_filter())
        vk_cap_api_12((uint32_t *)pProps);
}

static void host_vkGetPhysicalDeviceProperties2(void *pdev, void *pProps2)
{
    if (!p_vk_get_pdev_props2) return;
    p_vk_get_pdev_props2(pdev, pProps2);
    if (pProps2 && vk_need_pre17_filter())
        vk_cap_api_12((uint32_t *)((unsigned char *)pProps2 + 16));
}

static void host_vkGetPhysicalDeviceFeatures2(void *pdev, void *pFeats2)
{
    if (!p_vk_get_pdev_feats2) return;
    p_vk_get_pdev_feats2(pdev, pFeats2);
    if (pFeats2) {
        struct vk_hdr { uint32_t sType; uint32_t pad; void *pNext; };
        struct vk_hdr *node = (struct vk_hdr *)pFeats2;
        while (node) {
            if (node->sType == 1000270000U) {
                /* VkPhysicalDeviceHostImageCopyFeaturesEXT: 1 VkBool32 */
                *(uint32_t *)((unsigned char *)node + 16) = 0;
            } else if (vk_need_pre17_filter() && node->sType == 1000267000U) {
                /* VkPhysicalDeviceExtendedDynamicStateFeaturesEXT: 1 VkBool32 */
                *(uint32_t *)((unsigned char *)node + 16) = 0;
            } else if (vk_need_pre17_filter() && node->sType == 1000377000U) {
                /* VkPhysicalDeviceExtendedDynamicState2FeaturesEXT: 3 VkBool32s */
                memset((unsigned char *)node + 16, 0, 3 * 4);
            }
            node = (struct vk_hdr *)node->pNext;
        }
    }
}

static int32_t host_vkCreateX11Surface_common(void *inst, uint32_t win, uint64_t *pSurface)
{
    if (!p_vk_create_headless && inst && p_vk_gipa)
        p_vk_create_headless = (fn_vk_create_headless)p_vk_gipa(inst, "vkCreateHeadlessSurfaceEXT");
    if (!p_vk_create_headless || !pSurface) return -3;

    struct { uint32_t sType, pad0; const void *pNext; uint32_t flags, pad1; } hci;
    memset(&hci, 0, sizeof hci);
    hci.sType = 1000256000U; /* VK_STRUCTURE_TYPE_HEADLESS_SURFACE_CREATE_INFO_EXT */
    uint64_t surf = 0;
    int32_t rc = p_vk_create_headless(inst, &hci, NULL, &surf);
    if (rc != 0) return rc;

    uint32_t rid_base = 0;
    int xfd = x11_connect(&rid_base);
    uint32_t w = 300, h = 300;
    uint8_t depth = 24;
    uint32_t gc = 0;
    if (xfd >= 0) {
        (void)x11_get_geometry(xfd, win, &w, &h, &depth);
        gc = rid_base | 1U;
        x11_create_gc(xfd, gc, win);
    }

    pthread_mutex_lock(&g_vk_lock);
    for (int i = 0; i < ILX_X11_MAX_SURF; i++) {
        if (!g_x11_surfs[i].surf) {
            g_x11_surfs[i].surf = surf;
            g_x11_surfs[i].win = win;
            g_x11_surfs[i].x11_fd = xfd;
            g_x11_surfs[i].gc_id = gc;
            g_x11_surfs[i].depth = depth;
            g_x11_surfs[i].w = w;
            g_x11_surfs[i].h = h;
            xfd = -1;
            break;
        }
    }
    pthread_mutex_unlock(&g_vk_lock);
    if (xfd >= 0) close(xfd);

    *pSurface = surf;
    return 0;
}

static int32_t host_vkCreateXcbSurfaceKHR(void *inst, const void *ci, const void *alloc, uint64_t *pSurface)
{
    (void)alloc;
    if (!ci) return -3;
    uint32_t win = 0;
    memcpy(&win, (const unsigned char *)ci + 32, 4);
    return host_vkCreateX11Surface_common(inst, win, pSurface);
}

static int32_t host_vkCreateXlibSurfaceKHR(void *inst, const void *ci, const void *alloc, uint64_t *pSurface)
{
    (void)alloc;
    if (!ci) return -3;
    uint64_t win64 = 0;
    memcpy(&win64, (const unsigned char *)ci + 32, 8);
    return host_vkCreateX11Surface_common(inst, (uint32_t)win64, pSurface);
}

static uint32_t host_vkGetPhysicalDeviceX11PresentationSupportKHR(void *p, uint32_t q, void *c, uint64_t v)
{
    (void)p; (void)q; (void)c; (void)v;
    return 1; /* VK_TRUE */
}

static void host_vkDestroySurfaceKHR(void *inst, uint64_t surf, const void *alloc)
{
    (void)alloc;
    pthread_mutex_lock(&g_vk_lock);
    ilx_x11_surf_t *s = x11_surf_find(surf);
    if (s) {
        if (s->x11_fd >= 0) close(s->x11_fd);
        memset(s, 0, sizeof *s);
        s->x11_fd = -1;
    }
    pthread_mutex_unlock(&g_vk_lock);
    if (p_vk_destroy_surface) p_vk_destroy_surface(inst, surf, NULL);
}

static void patch_surface_caps(uint64_t surf, unsigned char *caps)
{
    pthread_mutex_lock(&g_vk_lock);
    ilx_x11_surf_t *s = x11_surf_find(surf);
    uint32_t w = 0, h = 0;
    if (s) {
        if (s->x11_fd >= 0 && x11_get_geometry(s->x11_fd, s->win, &w, &h, &s->depth) == 0 && w > 0 && h > 0) {
            s->w = w; s->h = h;
        }
        w = s->w; h = s->h;
    }
    pthread_mutex_unlock(&g_vk_lock);
    if (w > 0 && h > 0) {
        memcpy(caps + 8,  &w, 4);
        memcpy(caps + 12, &h, 4);
    }
    uint32_t usage = 0;
    memcpy(&usage, caps + 48, 4);
    usage |= 0x1U; /* VK_IMAGE_USAGE_TRANSFER_SRC_BIT */
    memcpy(caps + 48, &usage, 4);
}

static int32_t host_vkGetPhysicalDeviceSurfaceCapabilitiesKHR(void *pdev, uint64_t surf, void *pCaps)
{
    if (!p_vk_get_surf_caps) return -3;
    int32_t rc = p_vk_get_surf_caps(pdev, surf, pCaps);
    if (rc == 0 && pCaps) patch_surface_caps(surf, (unsigned char *)pCaps);
    return rc;
}

static int32_t host_vkGetPhysicalDeviceSurfaceCapabilities2KHR(void *pdev, const void *pInfo, void *pCaps2)
{
    if (!p_vk_get_surf_caps2) return -3;
    int32_t rc = p_vk_get_surf_caps2(pdev, pInfo, pCaps2);
    if (rc == 0 && pInfo && pCaps2) {
        uint64_t surf = 0;
        memcpy(&surf, (const unsigned char *)pInfo + 16, 8);
        patch_surface_caps(surf, (unsigned char *)pCaps2 + 16);
    }
    return rc;
}

static int32_t host_vkGetPhysicalDeviceSurfaceSupportKHR(void *pdev, uint32_t qfi, uint64_t surf, uint32_t *pSupp)
{
    if (p_vk_get_surf_supp) return p_vk_get_surf_supp(pdev, qfi, surf, pSupp);
    if (pSupp) *pSupp = 1;
    return 0;
}

static int32_t host_vkGetPhysicalDeviceSurfacePresentModesKHR(void *pdev, uint64_t surf,
                                                              uint32_t *pCount, uint32_t *pModes)
{
    pthread_mutex_lock(&g_vk_lock);
    int is_x11 = (x11_surf_find(surf) != NULL);
    pthread_mutex_unlock(&g_vk_lock);
    if (is_x11) {
        /* Advertise all 4 standard WSI present modes (IMMEDIATE, MAILBOX, FIFO,
           FIFO_RELAXED) so vkmark / games / Mesa Zink work without restricting
           to FIFO-only on iOS MoltenVK headless surfaces. */
        static const uint32_t k_modes[4] = { 0, 1, 2, 3 };
        if (!pModes) {
            if (pCount) *pCount = 4;
            return 0;
        }
        uint32_t cap = pCount ? *pCount : 0;
        uint32_t n = cap < 4 ? cap : 4;
        if (n > 0) memcpy(pModes, k_modes, (size_t)n * sizeof(uint32_t));
        if (pCount) *pCount = n;
        return (n < 4) ? 5 /* VK_INCOMPLETE */ : 0;
    }
    if (p_vk_get_surf_pmodes) return p_vk_get_surf_pmodes(pdev, surf, pCount, pModes);
    if (pCount) *pCount = 0;
    return -3;
}

static void sc_free_staging(ilx_vk_dev_t *d, ilx_x11_sc_t *sc)
{
    if (!d || !sc) return;
    if (sc->fence && d->destroy_fence) d->destroy_fence(d->dev, sc->fence, NULL);
    if (sc->cpool && d->destroy_cpool) d->destroy_cpool(d->dev, sc->cpool, NULL);
    if (sc->mapped && sc->mem && d->unmap_mem) d->unmap_mem(d->dev, sc->mem);
    if (sc->buf && d->destroy_buf) d->destroy_buf(d->dev, sc->buf, NULL);
    if (sc->mem && d->free_mem) d->free_mem(d->dev, sc->mem, NULL);
    sc->fence = 0; sc->cpool = 0; sc->cbuf = NULL;
    sc->mapped = NULL; sc->buf = 0; sc->mem = 0;
}

static int32_t host_vkCreateSwapchainKHR(void *dev, const void *ci, const void *alloc, uint64_t *pSc)
{
    (void)alloc;
    if (!p_vk_create_sc && p_vk_gdpa)
        p_vk_create_sc = (fn_vk_create_sc)p_vk_gdpa(dev, "vkCreateSwapchainKHR");
    if (!p_vk_get_sc_imgs && p_vk_gdpa)
        p_vk_get_sc_imgs = (fn_vk_get_sc_imgs)p_vk_gdpa(dev, "vkGetSwapchainImagesKHR");
    if (!p_vk_create_sc || !ci || !pSc) return -3;

    unsigned char ci_copy[104];
    memcpy(ci_copy, ci, sizeof ci_copy);
    uint64_t surf = 0;
    uint32_t fmt = 0, w = 0, h = 0, usage = 0;
    memcpy(&surf,  ci_copy + 24, 8);
    memcpy(&fmt,   ci_copy + 36, 4);
    memcpy(&w,     ci_copy + 44, 4);
    memcpy(&h,     ci_copy + 48, 4);
    memcpy(&usage, ci_copy + 56, 4);

    pthread_mutex_lock(&g_vk_lock);
    int is_x11 = (x11_surf_find(surf) != NULL);
    pthread_mutex_unlock(&g_vk_lock);

    if (is_x11) {
        usage |= 0x1U; /* VK_IMAGE_USAGE_TRANSFER_SRC_BIT for GPU->X11 readback */
        memcpy(ci_copy + 56, &usage, 4);
        /* MoltenVK headless surfaces always accept FIFO (2) without VSync stall;
           normalize IMMEDIATE/MAILBOX/FIFO_RELAXED (at offset 88) to FIFO so
           vkCreateSwapchainKHR succeeds on both macOS and iOS. */
        uint32_t pmode = 2U; /* VK_PRESENT_MODE_FIFO_KHR */
        memcpy(ci_copy + 88, &pmode, 4);
    }

    uint64_t sc_handle = 0;
    int32_t rc = p_vk_create_sc(dev, ci_copy, NULL, &sc_handle);
    if (rc != 0) return rc;
    *pSc = sc_handle;

    if (!is_x11 || w == 0 || h == 0) return 0;

    pthread_mutex_lock(&g_vk_lock);
    ilx_vk_dev_t *d = vk_dev_find(dev);
    ilx_x11_sc_t *slot = NULL;
    for (int i = 0; i < ILX_X11_MAX_SC; i++) {
        if (!g_x11_scs[i].sc) { slot = &g_x11_scs[i]; break; }
    }
    if (d && slot) {
        memset(slot, 0, sizeof *slot);
        slot->sc = sc_handle;
        slot->surf = surf;
        slot->dev = dev;
        slot->w = w;
        slot->h = h;
        slot->fmt = fmt;

        uint32_t cnt = 16;
        if (p_vk_get_sc_imgs && p_vk_get_sc_imgs(dev, sc_handle, &cnt, slot->imgs) == 0)
            slot->nimgs = cnt > 16 ? 16 : cnt;

        /* Create host-visible staging buffer + cmd pool/buf + fence for readback. */
        uint64_t bsz = (uint64_t)w * (uint64_t)h * 4ULL;
        struct { uint32_t sType, pad0; const void *pNext; uint32_t flags, pad1;
                 uint64_t size; uint32_t usage, share, qcnt, pad2; const uint32_t *pq; } bci;
        memset(&bci, 0, sizeof bci);
        bci.sType = 12; bci.size = bsz; bci.usage = 0x2U; /* TRANSFER_DST */
        if (d->create_buf && d->create_buf(dev, &bci, NULL, &slot->buf) == 0) {
            struct { uint64_t size, align; uint32_t typeBits, pad; } mr;
            memset(&mr, 0, sizeof mr);
            d->get_buf_mr(dev, slot->buf, &mr);

            struct { uint32_t mtCnt; struct { uint32_t flags, heap; } mt[32]; uint32_t pad[64]; } mp;
            memset(&mp, 0, sizeof mp);
            if (p_vk_get_pdev_mem_props && d->pdev)
                p_vk_get_pdev_mem_props(d->pdev, &mp);
            uint32_t mtype = 0xffffffffU;
            for (uint32_t i = 0; i < mp.mtCnt && i < 32; i++) {
                if ((mr.typeBits & (1U << i)) && (mp.mt[i].flags & 0x6U) == 0x6U) { mtype = i; break; }
            }
            if (mtype == 0xffffffffU) {
                for (uint32_t i = 0; i < mp.mtCnt && i < 32; i++) {
                    if ((mr.typeBits & (1U << i)) && (mp.mt[i].flags & 0x2U)) { mtype = i; break; }
                }
            }
            if (mtype != 0xffffffffU) {
                struct { uint32_t sType, pad0; const void *pNext; uint64_t sz; uint32_t mt, pad1; } mai;
                memset(&mai, 0, sizeof mai);
                mai.sType = 5; mai.sz = mr.size; mai.mt = mtype;
                if (d->alloc_mem(dev, &mai, NULL, &slot->mem) == 0 &&
                    d->bind_buf_mem(dev, slot->buf, slot->mem, 0) == 0) {
                    (void)d->map_mem(dev, slot->mem, 0, mr.size, 0, &slot->mapped);
                }
            }
        }
        struct { uint32_t sType, pad0; const void *pNext; uint32_t flags, qfi; } cpci;
        memset(&cpci, 0, sizeof cpci);
        cpci.sType = 39; cpci.flags = 0x2U; /* RESET_COMMAND_BUFFER */
        if (d->create_cpool && d->create_cpool(dev, &cpci, NULL, &slot->cpool) == 0) {
            struct { uint32_t sType, pad0; const void *pNext; uint64_t cp; uint32_t lvl, cnt; } cbai;
            memset(&cbai, 0, sizeof cbai);
            cbai.sType = 40; cbai.cp = slot->cpool; cbai.cnt = 1;
            (void)d->alloc_cbuf(dev, &cbai, &slot->cbuf);
        }
        struct { uint32_t sType, pad0; const void *pNext; uint32_t flags, pad1; } fci;
        memset(&fci, 0, sizeof fci);
        fci.sType = 8;
        if (d->create_fence) (void)d->create_fence(dev, &fci, NULL, &slot->fence);
    }
    pthread_mutex_unlock(&g_vk_lock);
    return 0;
}

static void host_vkDestroySwapchainKHR(void *dev, uint64_t sc_handle, const void *alloc)
{
    (void)alloc;
    pthread_mutex_lock(&g_vk_lock);
    ilx_x11_sc_t *sc = x11_sc_find(sc_handle);
    if (sc) {
        sc_free_staging(vk_dev_find(dev), sc);
        memset(sc, 0, sizeof *sc);
    }
    pthread_mutex_unlock(&g_vk_lock);
    if (!p_vk_destroy_sc && p_vk_gdpa)
        p_vk_destroy_sc = (fn_vk_destroy_sc)p_vk_gdpa(dev, "vkDestroySwapchainKHR");
    if (p_vk_destroy_sc) p_vk_destroy_sc(dev, sc_handle, NULL);
}

static int32_t host_vkQueuePresentKHR(void *queue, const void *pi)
{
    if (!p_vk_queue_present) return -3;
    if (!pi) return p_vk_queue_present(queue, pi);

    struct {
        uint32_t sType, pad0; const void *pNext;
        uint32_t waitCount, pad1; const uint64_t *pWaits;
        uint32_t scCount, pad2;   const uint64_t *pScs;
        const uint32_t *pIndices; int32_t *pResults;
    } pi_copy;
    memcpy(&pi_copy, pi, sizeof pi_copy);

    int consumed_waits = 0;
    for (uint32_t i = 0; i < pi_copy.scCount; i++) {
        uint64_t sc_h = pi_copy.pScs[i];
        uint32_t idx  = pi_copy.pIndices[i];

        pthread_mutex_lock(&g_vk_lock);
        ilx_x11_sc_t *sc = x11_sc_find(sc_h);
        ilx_vk_dev_t *d = sc ? vk_dev_find(sc->dev) : NULL;
        ilx_x11_surf_t *s = sc ? x11_surf_find(sc->surf) : NULL;
        if (sc && d && s && s->x11_fd >= 0 && sc->mapped && sc->cbuf && sc->fence && idx < sc->nimgs) {
            uint64_t img = sc->imgs[idx];
            struct { uint32_t sType, pad0; const void *pNext; uint32_t flags, pad1; const void *inh; } bi;
            memset(&bi, 0, sizeof bi);
            bi.sType = 42; bi.flags = 0x1U; /* ONE_TIME_SUBMIT */
            if (d->begin_cbuf(sc->cbuf, &bi) == 0) {
                struct {
                    uint32_t sType, pad0; const void *pNext;
                    uint32_t srcA, dstA, oldL, newL, srcQ, dstQ;
                    uint64_t image;
                    uint32_t aspect, baseMip, mipCnt, baseLay, layCnt, pad1;
                } bar;
                memset(&bar, 0, sizeof bar);
                bar.sType = 45;
                bar.srcA = 0x180U; /* COLOR_ATTACHMENT_WRITE | MEMORY_READ */
                bar.dstA = 0x800U; /* TRANSFER_READ */
                bar.oldL = 1000001002U; /* PRESENT_SRC_KHR */
                bar.newL = 6U;          /* TRANSFER_SRC_OPTIMAL */
                bar.srcQ = ~0U; bar.dstQ = ~0U;
                bar.image = img;
                bar.aspect = 1U; bar.mipCnt = 1U; bar.layCnt = 1U;
                d->cmd_barrier(sc->cbuf, 0x00000400U /* COLOR_ATTACH */, 0x00001000U /* TRANSFER */,
                               0, 0, NULL, 0, NULL, 1, &bar);

                struct {
                    uint64_t bufOff; uint32_t rowLen, imgH;
                    uint32_t aspect, mip, baseLay, layCnt;
                    int32_t ox, oy, oz; uint32_t ew, eh, ed;
                } region;
                memset(&region, 0, sizeof region);
                region.aspect = 1U; region.layCnt = 1U;
                region.ew = sc->w; region.eh = sc->h; region.ed = 1U;
                d->cmd_copy_i2b(sc->cbuf, img, 6U, sc->buf, 1, &region);

                bar.srcA = 0x800U; bar.dstA = 0U;
                bar.oldL = 6U; bar.newL = 1000001002U;
                d->cmd_barrier(sc->cbuf, 0x00001000U, 0x00002000U /* BOTTOM_OF_PIPE */,
                               0, 0, NULL, 0, NULL, 1, &bar);
                d->end_cbuf(sc->cbuf);

                uint32_t stages[16];
                uint32_t wc = (!consumed_waits && pi_copy.waitCount <= 16) ? pi_copy.waitCount : 0;
                for (uint32_t w = 0; w < wc; w++) stages[w] = 0x00001000U; /* TRANSFER */
                struct {
                    uint32_t sType, pad0; const void *pNext;
                    uint32_t waitCnt, pad1; const uint64_t *pWaits; const uint32_t *pStages;
                    uint32_t cbCnt, pad2;   void *const *pCbs;
                    uint32_t sigCnt, pad3;  const uint64_t *pSigs;
                } sub;
                memset(&sub, 0, sizeof sub);
                sub.sType = 4;
                sub.waitCnt = wc;
                sub.pWaits = wc ? pi_copy.pWaits : NULL;
                sub.pStages = wc ? stages : NULL;
                sub.cbCnt = 1;
                sub.pCbs = &sc->cbuf;

                d->reset_fences(d->dev, 1, &sc->fence);
                if (d->queue_submit(queue, 1, &sub, sc->fence) == 0) {
                    if (wc > 0) consumed_waits = 1;
                    d->wait_fences(d->dev, 1, &sc->fence, 1, ~0ULL);
                    int swap_rb = (sc->fmt == 37U || sc->fmt == 43U); /* R8G8B8A8_UNORM/SRGB */
                    x11_put_image(s->x11_fd, s->win, s->gc_id, s->depth,
                                  sc->w, sc->h, (const uint8_t *)sc->mapped, swap_rb);
                }
            }
        }
        pthread_mutex_unlock(&g_vk_lock);
    }

    if (consumed_waits) {
        pi_copy.waitCount = 0;
        pi_copy.pWaits = NULL;
    }
    return p_vk_queue_present(queue, &pi_copy);
}

static int32_t host_vkCreateInstance(const void *ci, const void *alloc, void *out)
{
    (void)alloc;
    if (!p_vk_create_inst) return -3; /* VK_ERROR_INITIALIZATION_FAILED */
    struct {
        uint32_t sType, pad0; const void *pNext; uint32_t flags, pad1;
        const void *pAppInfo; uint32_t layerCount, pad2; const char *const *ppLayers;
        uint32_t extCount, pad3; const char *const *ppExts;
    } ci_copy;
    const char *exts[128];
    const void *use_ci = ci;
    if (ci) {
        memcpy(&ci_copy, ci, sizeof ci_copy);
        if (ci_copy.extCount > 0 && ci_copy.extCount <= 120 && ci_copy.ppExts) {
            uint32_t k = 0;
            int need_headless = 0, has_headless = 0, has_surface = 0;
            for (uint32_t i = 0; i < ci_copy.extCount; i++) {
                const char *en = ci_copy.ppExts[i];
                if (strcmp(en, "VK_KHR_xcb_surface") == 0 || strcmp(en, "VK_KHR_xlib_surface") == 0) {
                    need_headless = 1;
                    continue;
                }
                if (strcmp(en, "VK_EXT_headless_surface") == 0) has_headless = 1;
                if (strcmp(en, "VK_KHR_surface") == 0) has_surface = 1;
                exts[k++] = en;
            }
            if (need_headless) {
                if (!has_surface)  exts[k++] = "VK_KHR_surface";
                if (!has_headless) exts[k++] = "VK_EXT_headless_surface";
            }
            ci_copy.extCount = k;
            ci_copy.ppExts = exts;
            use_ci = &ci_copy;
        }
    }
    int32_t rc = p_vk_create_inst(use_ci, NULL, out);
    if (rc == 0 && out && *(void **)out) {
        void *inst = *(void **)out;
        if (!p_vk_destroy_inst)       p_vk_destroy_inst       = (fn_vk_destroy_inst)p_vk_gipa(inst, "vkDestroyInstance");
        if (!p_vk_create_dev)         p_vk_create_dev         = (fn_vk_create_dev)p_vk_gipa(inst, "vkCreateDevice");
        if (!p_vk_gdpa)               p_vk_gdpa               = (fn_vk_gdpa)p_vk_gipa(inst, "vkGetDeviceProcAddr");
        if (!p_vk_enum_dev_ext)       p_vk_enum_dev_ext       = (fn_vk_enum_dev_ext)p_vk_gipa(inst, "vkEnumerateDeviceExtensionProperties");
        if (!p_vk_get_pdev_props)     p_vk_get_pdev_props     = (fn_vk_get_pdev_props)p_vk_gipa(inst, "vkGetPhysicalDeviceProperties");
        if (!p_vk_get_pdev_mem_props) p_vk_get_pdev_mem_props = (fn_vk_get_pdev_mem_props)p_vk_gipa(inst, "vkGetPhysicalDeviceMemoryProperties");
        if (!p_vk_create_headless)    p_vk_create_headless    = (fn_vk_create_headless)p_vk_gipa(inst, "vkCreateHeadlessSurfaceEXT");
        if (!p_vk_destroy_surface)    p_vk_destroy_surface    = (fn_vk_destroy_surface)p_vk_gipa(inst, "vkDestroySurfaceKHR");
        if (!p_vk_get_surf_caps)      p_vk_get_surf_caps      = (fn_vk_get_surf_caps)p_vk_gipa(inst, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR");
        if (!p_vk_get_surf_caps2)     p_vk_get_surf_caps2     = (fn_vk_get_surf_caps2)p_vk_gipa(inst, "vkGetPhysicalDeviceSurfaceCapabilities2KHR");
        if (!p_vk_get_surf_supp)      p_vk_get_surf_supp      = (fn_vk_get_surf_supp)p_vk_gipa(inst, "vkGetPhysicalDeviceSurfaceSupportKHR");
        if (!p_vk_get_surf_pmodes)    p_vk_get_surf_pmodes    = (fn_vk_get_surf_pmodes)p_vk_gipa(inst, "vkGetPhysicalDeviceSurfacePresentModesKHR");
        if (!p_vk_get_pdev_props2) {
            p_vk_get_pdev_props2 = (fn_vk_get_pdev_props2)p_vk_gipa(inst, "vkGetPhysicalDeviceProperties2");
            if (!p_vk_get_pdev_props2)
                p_vk_get_pdev_props2 = (fn_vk_get_pdev_props2)p_vk_gipa(inst, "vkGetPhysicalDeviceProperties2KHR");
        }
        if (!p_vk_get_pdev_feats2) {
            p_vk_get_pdev_feats2 = (fn_vk_get_pdev_feats2)p_vk_gipa(inst, "vkGetPhysicalDeviceFeatures2");
            if (!p_vk_get_pdev_feats2)
                p_vk_get_pdev_feats2 = (fn_vk_get_pdev_feats2)p_vk_gipa(inst, "vkGetPhysicalDeviceFeatures2KHR");
        }
    }
    return rc;
}
static void host_vkDestroyInstance(void *inst, const void *alloc)
{
    (void)alloc;
    if (p_vk_destroy_inst) p_vk_destroy_inst(inst, NULL);
}
static int32_t host_vkCreateDevice(void *pdev, const void *ci, const void *alloc, void *out)
{
    (void)alloc;
    if (!p_vk_create_dev) return -3;
    int32_t rc = p_vk_create_dev(pdev, ci, NULL, out);
    if (rc == 0 && out && *(void **)out && p_vk_gdpa) {
        void *dev = *(void **)out;
        if (!p_vk_destroy_dev)  p_vk_destroy_dev  = (fn_vk_destroy_dev)p_vk_gdpa(dev, "vkDestroyDevice");
        if (!p_vk_create_sc)    p_vk_create_sc    = (fn_vk_create_sc)p_vk_gdpa(dev, "vkCreateSwapchainKHR");
        if (!p_vk_destroy_sc)   p_vk_destroy_sc   = (fn_vk_destroy_sc)p_vk_gdpa(dev, "vkDestroySwapchainKHR");
        if (!p_vk_get_sc_imgs)  p_vk_get_sc_imgs  = (fn_vk_get_sc_imgs)p_vk_gdpa(dev, "vkGetSwapchainImagesKHR");
        if (!p_vk_queue_present) p_vk_queue_present = (fn_vk_queue_present)p_vk_gdpa(dev, "vkQueuePresentKHR");
        pthread_mutex_lock(&g_vk_lock);
        for (int i = 0; i < ILX_X11_MAX_DEV; i++) {
            if (!g_vk_devs[i].dev) {
                ilx_vk_dev_t *d = &g_vk_devs[i];
                memset(d, 0, sizeof *d);
                d->dev = dev; d->pdev = pdev;
                d->create_buf    = (fn_vk_create_buf)p_vk_gdpa(dev, "vkCreateBuffer");
                d->destroy_buf   = (fn_vk_destroy_buf)p_vk_gdpa(dev, "vkDestroyBuffer");
                d->get_buf_mr    = (fn_vk_get_buf_mr)p_vk_gdpa(dev, "vkGetBufferMemoryRequirements");
                d->alloc_mem     = (fn_vk_alloc_mem)p_vk_gdpa(dev, "vkAllocateMemory");
                d->free_mem      = (fn_vk_free_mem)p_vk_gdpa(dev, "vkFreeMemory");
                d->bind_buf_mem  = (fn_vk_bind_buf_mem)p_vk_gdpa(dev, "vkBindBufferMemory");
                d->map_mem       = (fn_vk_map_mem)p_vk_gdpa(dev, "vkMapMemory");
                d->unmap_mem     = (fn_vk_unmap_mem)p_vk_gdpa(dev, "vkUnmapMemory");
                d->create_cpool  = (fn_vk_create_cpool)p_vk_gdpa(dev, "vkCreateCommandPool");
                d->destroy_cpool = (fn_vk_destroy_cpool)p_vk_gdpa(dev, "vkDestroyCommandPool");
                d->alloc_cbuf    = (fn_vk_alloc_cbuf)p_vk_gdpa(dev, "vkAllocateCommandBuffers");
                d->begin_cbuf    = (fn_vk_begin_cbuf)p_vk_gdpa(dev, "vkBeginCommandBuffer");
                d->end_cbuf      = (fn_vk_end_cbuf)p_vk_gdpa(dev, "vkEndCommandBuffer");
                d->cmd_barrier   = (fn_vk_cmd_barrier)p_vk_gdpa(dev, "vkCmdPipelineBarrier");
                d->cmd_copy_i2b  = (fn_vk_cmd_copy_i2b)p_vk_gdpa(dev, "vkCmdCopyImageToBuffer");
                d->create_fence  = (fn_vk_create_fence)p_vk_gdpa(dev, "vkCreateFence");
                d->destroy_fence = (fn_vk_destroy_fence)p_vk_gdpa(dev, "vkDestroyFence");
                d->reset_fences  = (fn_vk_reset_fences)p_vk_gdpa(dev, "vkResetFences");
                d->wait_fences   = (fn_vk_wait_fences)p_vk_gdpa(dev, "vkWaitForFences");
                d->queue_submit  = (fn_vk_queue_submit)p_vk_gdpa(dev, "vkQueueSubmit");
                break;
            }
        }
        pthread_mutex_unlock(&g_vk_lock);
    }
    return rc;
}
static void host_vkDestroyDevice(void *dev, const void *alloc)
{
    (void)alloc;
    pthread_mutex_lock(&g_vk_lock);
    ilx_vk_dev_t *d = vk_dev_find(dev);
    if (d) {
        for (int i = 0; i < ILX_X11_MAX_SC; i++) {
            if (g_x11_scs[i].dev == dev) {
                sc_free_staging(d, &g_x11_scs[i]);
                memset(&g_x11_scs[i], 0, sizeof g_x11_scs[i]);
            }
        }
        memset(d, 0, sizeof *d);
    }
    pthread_mutex_unlock(&g_vk_lock);
    if (p_vk_destroy_dev) p_vk_destroy_dev(dev, NULL);
}
static void *host_vkGetInstanceProcAddr(void *inst, const char *name)
{
    return vk_resolve_gipa(inst, name);
}
static void *host_vkGetDeviceProcAddr(void *dev, const char *name)
{
    return vk_resolve_gdpa(dev, name);
}

static void *vk_resolve_gipa(void *inst, const char *name)
{
    if (!name || vk_ensure_loaded() != 0) return NULL;
    if (strcmp(name, "vkGetInstanceProcAddr") == 0 ||
        strcmp(name, "vk_icdGetInstanceProcAddr") == 0)
        return vk_wrap_fn((void *)host_vkGetInstanceProcAddr);
    if (strcmp(name, "vkGetDeviceProcAddr") == 0)
        return vk_wrap_fn((void *)host_vkGetDeviceProcAddr);
    if (strcmp(name, "vkEnumerateInstanceExtensionProperties") == 0)
        return vk_wrap_fn((void *)host_vkEnumerateInstanceExtensionProperties);
    if (strcmp(name, "vkCreateInstance") == 0)
        return vk_wrap_fn((void *)host_vkCreateInstance);
    if (strcmp(name, "vkDestroyInstance") == 0)
        return vk_wrap_fn((void *)host_vkDestroyInstance);
    if (strcmp(name, "vkCreateDevice") == 0)
        return vk_wrap_fn((void *)host_vkCreateDevice);
    if (strcmp(name, "vkDestroyDevice") == 0)
        return vk_wrap_fn((void *)host_vkDestroyDevice);
    if (strcmp(name, "vkEnumerateDeviceExtensionProperties") == 0) {
        if (!p_vk_enum_dev_ext && inst)
            p_vk_enum_dev_ext = (fn_vk_enum_dev_ext)p_vk_gipa(inst, name);
        return vk_wrap_fn((void *)host_vkEnumerateDeviceExtensionProperties);
    }
    if (strcmp(name, "vkGetPhysicalDeviceFeatures2") == 0 ||
        strcmp(name, "vkGetPhysicalDeviceFeatures2KHR") == 0) {
        if (!p_vk_get_pdev_feats2 && inst)
            p_vk_get_pdev_feats2 = (fn_vk_get_pdev_feats2)p_vk_gipa(inst, name);
        return vk_wrap_fn((void *)host_vkGetPhysicalDeviceFeatures2);
    }
    if (strcmp(name, "vkCreateXcbSurfaceKHR") == 0)
        return vk_wrap_fn((void *)host_vkCreateXcbSurfaceKHR);
    if (strcmp(name, "vkCreateXlibSurfaceKHR") == 0)
        return vk_wrap_fn((void *)host_vkCreateXlibSurfaceKHR);
    if (strcmp(name, "vkGetPhysicalDeviceXcbPresentationSupportKHR") == 0 ||
        strcmp(name, "vkGetPhysicalDeviceXlibPresentationSupportKHR") == 0)
        return vk_wrap_fn((void *)host_vkGetPhysicalDeviceX11PresentationSupportKHR);
    if (strcmp(name, "vkDestroySurfaceKHR") == 0) {
        if (!p_vk_destroy_surface && inst)
            p_vk_destroy_surface = (fn_vk_destroy_surface)p_vk_gipa(inst, name);
        return vk_wrap_fn((void *)host_vkDestroySurfaceKHR);
    }
    if (strcmp(name, "vkGetPhysicalDeviceSurfaceCapabilitiesKHR") == 0) {
        if (!p_vk_get_surf_caps && inst)
            p_vk_get_surf_caps = (fn_vk_get_surf_caps)p_vk_gipa(inst, name);
        return vk_wrap_fn((void *)host_vkGetPhysicalDeviceSurfaceCapabilitiesKHR);
    }
    if (strcmp(name, "vkGetPhysicalDeviceSurfaceCapabilities2KHR") == 0) {
        if (!p_vk_get_surf_caps2 && inst)
            p_vk_get_surf_caps2 = (fn_vk_get_surf_caps2)p_vk_gipa(inst, name);
        return vk_wrap_fn((void *)host_vkGetPhysicalDeviceSurfaceCapabilities2KHR);
    }
    if (strcmp(name, "vkGetPhysicalDeviceSurfaceSupportKHR") == 0) {
        if (!p_vk_get_surf_supp && inst)
            p_vk_get_surf_supp = (fn_vk_get_surf_supp)p_vk_gipa(inst, name);
        return vk_wrap_fn((void *)host_vkGetPhysicalDeviceSurfaceSupportKHR);
    }
    if (strcmp(name, "vkGetPhysicalDeviceSurfacePresentModesKHR") == 0) {
        if (!p_vk_get_surf_pmodes && inst)
            p_vk_get_surf_pmodes = (fn_vk_get_surf_pmodes)p_vk_gipa(inst, name);
        return vk_wrap_fn((void *)host_vkGetPhysicalDeviceSurfacePresentModesKHR);
    }
    if (strcmp(name, "vkCreateSwapchainKHR") == 0)
        return vk_wrap_fn((void *)host_vkCreateSwapchainKHR);
    if (strcmp(name, "vkDestroySwapchainKHR") == 0)
        return vk_wrap_fn((void *)host_vkDestroySwapchainKHR);
    if (strcmp(name, "vkQueuePresentKHR") == 0)
        return vk_wrap_fn((void *)host_vkQueuePresentKHR);
    if (vk_need_pre17_filter()) {
        if (strcmp(name, "vkGetPhysicalDeviceProperties") == 0) {
            if (!p_vk_get_pdev_props && inst)
                p_vk_get_pdev_props = (fn_vk_get_pdev_props)p_vk_gipa(inst, name);
            return vk_wrap_fn((void *)host_vkGetPhysicalDeviceProperties);
        }
        if (strcmp(name, "vkGetPhysicalDeviceProperties2") == 0 ||
            strcmp(name, "vkGetPhysicalDeviceProperties2KHR") == 0) {
            if (!p_vk_get_pdev_props2 && inst)
                p_vk_get_pdev_props2 = (fn_vk_get_pdev_props2)p_vk_gipa(inst, name);
            return vk_wrap_fn((void *)host_vkGetPhysicalDeviceProperties2);
        }
    }
    void *fn = p_vk_gipa(inst, name);
    return vk_wrap_fn(fn);
}

static void *vk_resolve_gdpa(void *dev, const char *name)
{
    if (!name || vk_ensure_loaded() != 0 || !p_vk_gdpa) return NULL;
    if (strcmp(name, "vkGetDeviceProcAddr") == 0)
        return vk_wrap_fn((void *)host_vkGetDeviceProcAddr);
    if (strcmp(name, "vkDestroyDevice") == 0)
        return vk_wrap_fn((void *)host_vkDestroyDevice);
    if (strcmp(name, "vkCreateSwapchainKHR") == 0) {
        if (!p_vk_create_sc) p_vk_create_sc = (fn_vk_create_sc)p_vk_gdpa(dev, name);
        return vk_wrap_fn((void *)host_vkCreateSwapchainKHR);
    }
    if (strcmp(name, "vkDestroySwapchainKHR") == 0) {
        if (!p_vk_destroy_sc) p_vk_destroy_sc = (fn_vk_destroy_sc)p_vk_gdpa(dev, name);
        return vk_wrap_fn((void *)host_vkDestroySwapchainKHR);
    }
    if (strcmp(name, "vkQueuePresentKHR") == 0) {
        if (!p_vk_queue_present) p_vk_queue_present = (fn_vk_queue_present)p_vk_gdpa(dev, name);
        return vk_wrap_fn((void *)host_vkQueuePresentKHR);
    }
    void *fn = p_vk_gdpa(dev, name);
    return vk_wrap_fn(fn);
}
#endif

/* Cached compiled compute pipelines (avoids recompiling MSL on hot loops). */
#define ILX_PSO_CACHE_MAX 8
static struct {
    uint64_t hash;
    ilx_id   pso;
    uint64_t max_tg;
} g_pso_cache[ILX_PSO_CACHE_MAX];
static int g_pso_next;

static ilx_sel S(const char *name) { return p_sel_registerName(name); }

static uint64_t fnv1a_2(const char *a, const char *b)
{
    uint64_t h = 14695981039346656037ULL;
    for (const unsigned char *p = (const unsigned char *)a; *p; p++) {
        h ^= *p; h *= 1099511628211ULL;
    }
    h ^= 0xff; h *= 1099511628211ULL;
    for (const unsigned char *p = (const unsigned char *)b; *p; p++) {
        h ^= *p; h *= 1099511628211ULL;
    }
    return h ? h : 1;
}

static int gpu_ensure_loaded(void)
{
    if (g_gpu_state) return g_gpu_state > 0 ? 0 : -1;

    void *h_objc = dlopen("/usr/lib/libobjc.A.dylib", RTLD_LAZY);
    void *h_mtl  = dlopen("/System/Library/Frameworks/Metal.framework/Metal", RTLD_LAZY);
    if (!h_objc || !h_mtl) { g_gpu_state = -1; return -1; }

    p_objc_getClass    = (fn_objc_get_class)dlsym(h_objc, "objc_getClass");
    p_sel_registerName = (fn_sel_register)dlsym(h_objc, "sel_registerName");
    g_msg_send         = dlsym(h_objc, "objc_msgSend");
    p_pool_push        = (fn_pool_push)dlsym(h_objc, "objc_autoreleasePoolPush");
    p_pool_pop         = (fn_pool_pop)dlsym(h_objc, "objc_autoreleasePoolPop");
    fn_mtl_create_dev create_dev = (fn_mtl_create_dev)dlsym(h_mtl, "MTLCreateSystemDefaultDevice");

    if (!p_objc_getClass || !p_sel_registerName || !g_msg_send || !create_dev) {
        g_gpu_state = -1;
        return -1;
    }

    g_cls_nsstring = p_objc_getClass("NSString");
    g_dev = create_dev();
    if (!g_dev || !g_cls_nsstring) { g_gpu_state = -1; return -1; }

    g_queue = ((ilx_id (*)(ilx_id, ilx_sel))g_msg_send)(g_dev, S("newCommandQueue"));
    if (!g_queue) { g_gpu_state = -1; return -1; }

    /* Probe MoltenVK / KosmicKrisp Vulkan ICD availability. */
#ifdef __aarch64__
    vk_ensure_loaded();
#endif

    g_gpu_state = 1;
    return 0;
}

static ilx_id nsstring_utf8(const char *s)
{
    return ((ilx_id (*)(ilx_id, ilx_sel, const char *))g_msg_send)(
        g_cls_nsstring, S("stringWithUTF8String:"), s);
}

static int gpu_get_pso(const char *src, const char *fn_name, ilx_id *pso_out, uint64_t *max_tg_out)
{
    uint64_t h = fnv1a_2(src, fn_name);
    for (int i = 0; i < ILX_PSO_CACHE_MAX; i++) {
        if (g_pso_cache[i].hash == h && g_pso_cache[i].pso) {
            *pso_out = g_pso_cache[i].pso;
            *max_tg_out = g_pso_cache[i].max_tg;
            return 0;
        }
    }

    ilx_id ns_src = nsstring_utf8(src);
    ilx_id ns_fn  = nsstring_utf8(fn_name);
    ilx_id err = NULL;
    ilx_id lib = ((ilx_id (*)(ilx_id, ilx_sel, ilx_id, ilx_id, ilx_id *))g_msg_send)(
        g_dev, S("newLibraryWithSource:options:error:"), ns_src, NULL, &err);
    if (!lib) return -ILX_EINVAL;

    ilx_id fn = ((ilx_id (*)(ilx_id, ilx_sel, ilx_id))g_msg_send)(
        lib, S("newFunctionWithName:"), ns_fn);
    if (!fn) {
        ((void (*)(ilx_id, ilx_sel))g_msg_send)(lib, S("release"));
        return -ILX_ENOENT;
    }

    err = NULL;
    ilx_id pso = ((ilx_id (*)(ilx_id, ilx_sel, ilx_id, ilx_id *))g_msg_send)(
        g_dev, S("newComputePipelineStateWithFunction:error:"), fn, &err);
    ((void (*)(ilx_id, ilx_sel))g_msg_send)(fn, S("release"));
    ((void (*)(ilx_id, ilx_sel))g_msg_send)(lib, S("release"));
    if (!pso) return -ILX_EINVAL;

    uint64_t max_tg = ((uint64_t (*)(ilx_id, ilx_sel))g_msg_send)(
        pso, S("maxTotalThreadsPerThreadgroup"));

    int slot = g_pso_next++ % ILX_PSO_CACHE_MAX;
    if (g_pso_cache[slot].pso)
        ((void (*)(ilx_id, ilx_sel))g_msg_send)(g_pso_cache[slot].pso, S("release"));
    g_pso_cache[slot].hash   = h;
    g_pso_cache[slot].pso    = pso;
    g_pso_cache[slot].max_tg = max_tg ? max_tg : 256;

    *pso_out    = pso;
    *max_tg_out = g_pso_cache[slot].max_tg;
    return 0;
}

static int64_t mod_gpu_dispatch(uint64_t op, uint64_t a0, uint64_t a1,
                                uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5)
{
    (void)a1; (void)a2; (void)a3; (void)a4; (void)a5;
    if (gpu_ensure_loaded() != 0) return -ILX_ENOSYS;

    void *pool = p_pool_push ? p_pool_push() : NULL;
    int64_t ret = 0;

    switch (op) {
    case ILX_HC_GPU_INFO: {
        ilx_gpu_info *info = (ilx_gpu_info *)(uintptr_t)a0;
        if (!info) { ret = -ILX_EINVAL; break; }
        memset(info, 0, sizeof *info);
        ilx_id ns_name = ((ilx_id (*)(ilx_id, ilx_sel))g_msg_send)(g_dev, S("name"));
        const char *utf8 = ns_name
            ? ((const char *(*)(ilx_id, ilx_sel))g_msg_send)(ns_name, S("UTF8String"))
            : "Apple GPU";
        snprintf(info->name, sizeof info->name, "%s", utf8 ? utf8 : "Apple GPU");
        info->has_unified_memory =
            ((uint8_t (*)(ilx_id, ilx_sel))g_msg_send)(g_dev, S("hasUnifiedMemory")) ? 1U : 0U;
        info->recommended_max_working_set =
            ((uint64_t (*)(ilx_id, ilx_sel))g_msg_send)(g_dev, S("recommendedMaxWorkingSetSize"));
#ifdef __aarch64__
        ilx_mtl_size tg =
            ((ilx_mtl_size (*)(ilx_id, ilx_sel))g_msg_send)(g_dev, S("maxThreadsPerThreadgroup"));
        info->max_threads_per_group_x = tg.width;
        info->max_threads_per_group_y = tg.height;
        info->max_threads_per_group_z = tg.depth;
#else
        info->max_threads_per_group_x = 1024;
        info->max_threads_per_group_y = 1024;
        info->max_threads_per_group_z = 64;
#endif
        info->has_moltenvk = g_has_moltenvk;
        ret = 0;
        break;
    }

    case ILX_HC_GPU_COMPUTE: {
        ilx_gpu_compute_req *req = (ilx_gpu_compute_req *)(uintptr_t)a0;
        if (!req || !req->msl_source || !req->fn_name ||
            req->nbufs == 0 || req->nbufs > 8 || req->grid_x == 0) {
            ret = -ILX_EINVAL;
            break;
        }
        ilx_id pso = NULL;
        uint64_t max_tg = 256;
        int rc = gpu_get_pso((const char *)(uintptr_t)req->msl_source,
                             (const char *)(uintptr_t)req->fn_name,
                             &pso, &max_tg);
        if (rc != 0) { ret = rc; break; }

        ilx_id bufs[8] = { 0 };
        uint32_t nocopy_mask = 0;
        int ok = 1;
        for (uint32_t i = 0; i < req->nbufs; i++) {
            uint64_t ptr = req->buf_ptrs[i];
            uint64_t sz  = req->buf_sizes[i];
            if (!ptr || !sz) { ok = 0; break; }
            /* Apple Silicon Unified Memory true zero-copy when 16KB page-aligned! */
            if ((req->flags & ILX_GPU_REQ_NOCOPY) &&
                (ptr & ILX_PAGE_MASK) == 0 && (sz & ILX_PAGE_MASK) == 0) {
                bufs[i] = ((ilx_id (*)(ilx_id, ilx_sel, void *, uint64_t, uint64_t, ilx_id))g_msg_send)(
                    g_dev, S("newBufferWithBytesNoCopy:length:options:deallocator:"),
                    (void *)(uintptr_t)ptr, sz, 0ULL /* MTLResourceStorageModeShared */, NULL);
                if (bufs[i]) {
                    nocopy_mask |= (1U << i);
                    continue;
                }
            }
            if (req->buf_flags[i] & ILX_GPU_BUF_READ) {
                bufs[i] = ((ilx_id (*)(ilx_id, ilx_sel, const void *, uint64_t, uint64_t))g_msg_send)(
                    g_dev, S("newBufferWithBytes:length:options:"),
                    (const void *)(uintptr_t)ptr, sz, 0ULL);
            } else {
                bufs[i] = ((ilx_id (*)(ilx_id, ilx_sel, uint64_t, uint64_t))g_msg_send)(
                    g_dev, S("newBufferWithLength:options:"), sz, 0ULL);
            }
            if (!bufs[i]) { ok = 0; break; }
        }
        if (!ok) {
            for (uint32_t i = 0; i < req->nbufs; i++)
                if (bufs[i]) ((void (*)(ilx_id, ilx_sel))g_msg_send)(bufs[i], S("release"));
            ret = -ILX_ENOMEM;
            break;
        }

        ilx_id cmd = ((ilx_id (*)(ilx_id, ilx_sel))g_msg_send)(g_queue, S("commandBuffer"));
        ilx_id enc = ((ilx_id (*)(ilx_id, ilx_sel))g_msg_send)(cmd, S("computeCommandEncoder"));
        ((void (*)(ilx_id, ilx_sel, ilx_id))g_msg_send)(enc, S("setComputePipelineState:"), pso);
        for (uint32_t i = 0; i < req->nbufs; i++) {
            ((void (*)(ilx_id, ilx_sel, ilx_id, uint64_t, uint64_t))g_msg_send)(
                enc, S("setBuffer:offset:atIndex:"), bufs[i], 0ULL, (uint64_t)i);
        }

        uint64_t gy = req->grid_y ? req->grid_y : 1;
        ilx_mtl_size grid = { req->grid_x, gy, 1 };
        ilx_mtl_size tg;
        if (gy > 1) {
            tg.width  = req->grid_x < 16 ? req->grid_x : 16;
            tg.height = gy < 16 ? gy : 16;
            tg.depth  = 1;
        } else {
            uint64_t tgx = max_tg < 256 ? max_tg : 256;
            if (req->grid_x < tgx) tgx = req->grid_x;
            tg.width = tgx; tg.height = 1; tg.depth = 1;
        }
        ((void (*)(ilx_id, ilx_sel, ilx_mtl_size, ilx_mtl_size))g_msg_send)(
            enc, S("dispatchThreads:threadsPerThreadgroup:"), grid, tg);
        ((void (*)(ilx_id, ilx_sel))g_msg_send)(enc, S("endEncoding"));

        static mach_timebase_info_data_t tb;
        if (!tb.denom) mach_timebase_info(&tb);
        uint64_t t0 = mach_absolute_time();
        ((void (*)(ilx_id, ilx_sel))g_msg_send)(cmd, S("commit"));
        ((void (*)(ilx_id, ilx_sel))g_msg_send)(cmd, S("waitUntilCompleted"));
        uint64_t t1 = mach_absolute_time();
        req->out_gpu_ns = (t1 - t0) * (uint64_t)tb.numer / (uint64_t)tb.denom;
        req->out_nocopy_mask = nocopy_mask;

        /* Copy back any non-nocopy output buffers. */
        for (uint32_t i = 0; i < req->nbufs; i++) {
            if ((req->buf_flags[i] & ILX_GPU_BUF_WRITE) && !(nocopy_mask & (1U << i))) {
                void *src_p = ((void *(*)(ilx_id, ilx_sel))g_msg_send)(bufs[i], S("contents"));
                if (src_p) memcpy((void *)(uintptr_t)req->buf_ptrs[i], src_p, (size_t)req->buf_sizes[i]);
            }
            ((void (*)(ilx_id, ilx_sel))g_msg_send)(bufs[i], S("release"));
        }
        ret = 0;
        break;
    }

#ifdef __aarch64__
    case ILX_HC_GPU_VK_NEGOTIATE: {
        uint32_t *ver = (uint32_t *)(uintptr_t)a0;
        if (!ver) { ret = -ILX_EINVAL; break; }
        if (vk_ensure_loaded() != 0) { ret = -ILX_ENOSYS; break; }
        if (p_vk_negotiate) {
            ret = (int64_t)p_vk_negotiate(ver);
        } else {
            if (*ver > 5) *ver = 5;
            ret = 0;
        }
        break;
    }
    case ILX_HC_GPU_VK_GIPA:
        ret = (int64_t)(uintptr_t)vk_resolve_gipa((void *)(uintptr_t)a0,
                                                  (const char *)(uintptr_t)a1);
        break;
    case ILX_HC_GPU_VK_GDPA:
        ret = (int64_t)(uintptr_t)vk_resolve_gdpa((void *)(uintptr_t)a0,
                                                  (const char *)(uintptr_t)a1);
        break;
    case ILX_HC_GPU_VK_PDEV_GIPA: {
        if (vk_ensure_loaded() != 0 || !p_vk_pdev_gipa) { ret = 0; break; }
        void *fn = p_vk_pdev_gipa((void *)(uintptr_t)a0, (const char *)(uintptr_t)a1);
        ret = (int64_t)(uintptr_t)vk_wrap_fn(fn);
        break;
    }
#endif

    default:
        ret = -ILX_ENOSYS;
        break;
    }

    if (p_pool_pop && pool) p_pool_pop(pool);
    return ret;
}

void ilx_mod_gpu_init(void)
{
    ilx_hostcall_register(ILX_HC_MOD_GPU, "gpu-metal", mod_gpu_dispatch);
}

#endif /* ILX_MOD_GPU */

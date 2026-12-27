/*
 * libilx_egl.c - Distro- & libc-independent Linux aarch64 EGL 1.5 bridge
 * to Darwin native OpenGLES.framework (iOS) / OpenGL.framework (macOS)
 * via ilinux Host-Call (ILX_HC_MOD_GLES = 4).
 *
 * Built with -nostdlib -ffreestanding -shared -fPIC (DT_NEEDED is EMPTY).
 * Works on Alpine (musl), Debian/Ubuntu (glibc), etc., completely separate
 * from Vulkan / MoltenVK.
 */
#include <stdint.h>
#include <stddef.h>

#define LX_ilx_hostcall          900
#define ILX_HC_MOD_GLES          4

#define ILX_HC_GLES_INFO         0
#define ILX_HC_GLES_GET_PROC     1
#define ILX_HC_GLES_CREATE_CTX   2
#define ILX_HC_GLES_DESTROY_CTX  3
#define ILX_HC_GLES_CREATE_SURF  4
#define ILX_HC_GLES_DESTROY_SURF 5
#define ILX_HC_GLES_MAKE_CURRENT 6
#define ILX_HC_GLES_SWAP_BUFFERS 7
#define ILX_HC_GLES_QUERY_SURF   8
#define ILX_HC_GLES_X11_INFO     9

/* ---- EGL Types & Constants ---- */
typedef int32_t   EGLint;
typedef uint32_t  EGLBoolean;
typedef uint32_t  EGLenum;
typedef intptr_t  EGLAttrib;
typedef uint64_t  EGLTime;
typedef void     *EGLDisplay;
typedef void     *EGLConfig;
typedef void     *EGLSurface;
typedef void     *EGLContext;
typedef void     *EGLSync;
typedef void     *EGLImage;
typedef void     *EGLClientBuffer;
typedef void     *EGLNativeDisplayType;
typedef uintptr_t EGLNativeWindowType;
typedef uintptr_t EGLNativePixmapType;
typedef void    (*__eglMustCastToProperFunctionPointerType)(void);

#define EGL_FALSE                       0
#define EGL_TRUE                        1
#define EGL_DONT_CARE                   ((EGLint)-1)
#define EGL_NO_DISPLAY                  ((EGLDisplay)0)
#define EGL_NO_CONTEXT                  ((EGLContext)0)
#define EGL_NO_SURFACE                  ((EGLSurface)0)
#define EGL_NO_SYNC                     ((EGLSync)0)
#define EGL_NO_IMAGE                    ((EGLImage)0)
#define EGL_DEFAULT_DISPLAY             ((EGLNativeDisplayType)0)

#define EGL_SUCCESS                     0x3000
#define EGL_NOT_INITIALIZED             0x3001
#define EGL_BAD_ACCESS                  0x3002
#define EGL_BAD_ALLOC                   0x3003
#define EGL_BAD_ATTRIBUTE               0x3004
#define EGL_BAD_CONFIG                  0x3005
#define EGL_BAD_CONTEXT                 0x3006
#define EGL_BAD_CURRENT_SURFACE         0x3007
#define EGL_BAD_DISPLAY                 0x3008
#define EGL_BAD_MATCH                   0x3009
#define EGL_BAD_NATIVE_PIXMAP           0x300A
#define EGL_BAD_NATIVE_WINDOW           0x300B
#define EGL_BAD_PARAMETER               0x300C
#define EGL_BAD_SURFACE                 0x300D

#define EGL_BUFFER_SIZE                 0x3020
#define EGL_ALPHA_SIZE                  0x3021
#define EGL_BLUE_SIZE                   0x3022
#define EGL_GREEN_SIZE                  0x3023
#define EGL_RED_SIZE                    0x3024
#define EGL_DEPTH_SIZE                  0x3025
#define EGL_STENCIL_SIZE                0x3026
#define EGL_CONFIG_CAVEAT               0x3027
#define EGL_CONFIG_ID                   0x3028
#define EGL_LEVEL                       0x3029
#define EGL_MAX_PBUFFER_HEIGHT          0x302A
#define EGL_MAX_PBUFFER_PIXELS          0x302B
#define EGL_MAX_PBUFFER_WIDTH           0x302C
#define EGL_NATIVE_RENDERABLE           0x302D
#define EGL_NATIVE_VISUAL_ID            0x302E
#define EGL_NATIVE_VISUAL_TYPE          0x302F
#define EGL_SAMPLES                     0x3031
#define EGL_SAMPLE_BUFFERS              0x3032
#define EGL_SURFACE_TYPE                0x3033
#define EGL_TRANSPARENT_TYPE            0x3034
#define EGL_TRANSPARENT_BLUE_VALUE      0x3035
#define EGL_TRANSPARENT_GREEN_VALUE     0x3036
#define EGL_TRANSPARENT_RED_VALUE       0x3037
#define EGL_NONE                        0x3038
#define EGL_BIND_TO_TEXTURE_RGB         0x3039
#define EGL_BIND_TO_TEXTURE_RGBA        0x303A
#define EGL_MIN_SWAP_INTERVAL           0x303B
#define EGL_MAX_SWAP_INTERVAL           0x303C
#define EGL_LUMINANCE_SIZE              0x303D
#define EGL_ALPHA_MASK_SIZE             0x303E
#define EGL_COLOR_BUFFER_TYPE           0x303F
#define EGL_RENDERABLE_TYPE             0x3040
#define EGL_CONFORMANT                  0x3042
#define EGL_RGB_BUFFER                  0x308E
#define EGL_PBUFFER_BIT                 0x0001
#define EGL_PIXMAP_BIT                  0x0002
#define EGL_WINDOW_BIT                  0x0004
#define EGL_OPENGL_ES_BIT               0x0001
#define EGL_OPENGL_ES2_BIT              0x0004
#define EGL_OPENGL_BIT                  0x0008
#define EGL_OPENGL_ES3_BIT              0x0040

#define EGL_VENDOR                      0x3053
#define EGL_VERSION                     0x3054
#define EGL_EXTENSIONS                  0x3055
#define EGL_HEIGHT                      0x3056
#define EGL_WIDTH                       0x3057
#define EGL_LARGEST_PBUFFER             0x3058
#define EGL_DRAW                        0x3059
#define EGL_READ                        0x305A
#define EGL_CORE_NATIVE_ENGINE          0x305B
#define EGL_TEXTURE_FORMAT              0x3080
#define EGL_TEXTURE_TARGET              0x3081
#define EGL_MIPMAP_TEXTURE              0x3082
#define EGL_MIPMAP_LEVEL                0x3083
#define EGL_RENDER_BUFFER               0x3086
#define EGL_BACK_BUFFER                 0x3084
#define EGL_SINGLE_BUFFER               0x3085
#define EGL_CLIENT_APIS                 0x308D
#define EGL_SWAP_BEHAVIOR               0x3093
#define EGL_BUFFER_PRESERVED            0x3094
#define EGL_BUFFER_DESTROYED            0x3095
#define EGL_CONTEXT_CLIENT_TYPE         0x3097
#define EGL_CONTEXT_CLIENT_VERSION      0x3098
#define EGL_CONTEXT_MAJOR_VERSION       0x3098
#define EGL_CONTEXT_MINOR_VERSION       0x30FB
#define EGL_OPENGL_ES_API               0x30A0
#define EGL_OPENGL_API                  0x30A2
#define EGL_CONDITION_SATISFIED         0x30F6
#define EGL_SYNC_TYPE                   0x30F7
#define EGL_SYNC_STATUS                 0x30F1
#define EGL_SIGNALED                    0x30F2
#define EGL_SYNC_CONDITION              0x30F8
#define EGL_SYNC_FENCE                  0x30F9
#define EGL_SYNC_PRIOR_COMMANDS_COMPLETE 0x30F0
#define EGL_HORIZONTAL_RESOLUTION       0x3090
#define EGL_VERTICAL_RESOLUTION         0x3091
#define EGL_PIXEL_ASPECT_RATIO          0x3092

/* ---- Hostcall Helper ---- */
typedef int64_t (*ilx_hc_fn)(uint64_t, uint64_t, uint64_t, uint64_t,
                             uint64_t, uint64_t, uint64_t, uint64_t);
static ilx_hc_fn g_hc;

static inline ilx_hc_fn ilx_get_hc(void)
{
    if (g_hc) return g_hc;
    register uint64_t x8 __asm__("x8") = LX_ilx_hostcall;
    register int64_t  x0 __asm__("x0") = 0;
    __asm__ volatile("svc #0" : "=r"(x0) : "r"(x8) : "memory");
    if (x0 > 0) g_hc = (ilx_hc_fn)(uintptr_t)x0;
    return g_hc;
}

static int ilx_streq(const char *a, const char *b)
{
    if (!a || !b) return 0;
    while (*a && *b) {
        if (*a != *b) return 0;
        a++; b++;
    }
    return *a == *b;
}

/* ---- State ---- */
typedef struct {
    EGLint id;
    EGLint r, g, b, a;
    EGLint depth, stencil;
} ilx_egl_cfg_t;

static const ilx_egl_cfg_t k_cfgs[4] = {
    { 1, 8, 8, 8, 8, 24, 8 },
    { 2, 8, 8, 8, 0, 24, 8 },
    { 3, 8, 8, 8, 8, 16, 0 },
    { 4, 8, 8, 8, 8,  0, 0 },
};

typedef struct {
    int      used;
    int      pending_destroy;
    uint32_t host_id;
    EGLint   cfg_id;
    EGLint   major;
    EGLint   minor;
} ilx_egl_ctx_t;

typedef struct {
    int      used;
    int      pending_destroy;
    uint32_t host_id;
    EGLint   cfg_id;
    int      kind; /* 0=pbuffer, 1=window, 2=pixmap */
    uint32_t w;
    uint32_t h;
} ilx_egl_surf_t;

#define ILX_EGL_MAX_CTX   32
#define ILX_EGL_MAX_SURF  64
#define ILX_EGL_MAX_THR   32

typedef struct {
    uint64_t   tp;
    EGLint     err;
    EGLenum    api;
    EGLDisplay cur_dpy;
    EGLContext cur_ctx;
    EGLSurface cur_draw;
    EGLSurface cur_read;
} ilx_egl_thr_t;

static int            g_dpy_inited;
static uint32_t       g_x11_visual_id;
static uint32_t       g_x11_depth = 24;
static ilx_egl_ctx_t  g_ctxs[ILX_EGL_MAX_CTX];
static ilx_egl_surf_t g_surfs[ILX_EGL_MAX_SURF];
static ilx_egl_thr_t  g_thrs[ILX_EGL_MAX_THR];
static uint32_t       g_sync_seq = 1;

static inline uint64_t ilx_cur_tp(void)
{
    uint64_t tp = 0;
    __asm__ volatile("mrs %0, tpidr_el0" : "=r"(tp));
    return tp ? tp : 1ULL;
}

static ilx_egl_thr_t *ilx_thr(void)
{
    uint64_t tp = ilx_cur_tp();
    for (int i = 0; i < ILX_EGL_MAX_THR; i++) {
        if (g_thrs[i].tp == tp) return &g_thrs[i];
    }
    for (int i = 0; i < ILX_EGL_MAX_THR; i++) {
        if (__sync_bool_compare_and_swap(&g_thrs[i].tp, 0ULL, tp)) {
            g_thrs[i].err      = EGL_SUCCESS;
            g_thrs[i].api      = EGL_OPENGL_ES_API;
            g_thrs[i].cur_dpy  = EGL_NO_DISPLAY;
            g_thrs[i].cur_ctx  = EGL_NO_CONTEXT;
            g_thrs[i].cur_draw = EGL_NO_SURFACE;
            g_thrs[i].cur_read = EGL_NO_SURFACE;
            return &g_thrs[i];
        }
    }
    return &g_thrs[0];
}

#define t_err      (ilx_thr()->err)
#define t_api      (ilx_thr()->api)
#define t_cur_dpy  (ilx_thr()->cur_dpy)
#define t_cur_ctx  (ilx_thr()->cur_ctx)
#define t_cur_draw (ilx_thr()->cur_draw)
#define t_cur_read (ilx_thr()->cur_read)

#define ILX_DEFAULT_DPY ((EGLDisplay)(uintptr_t)0x1001)

static int cfg_from_handle(EGLConfig cfg)
{
    uintptr_t idx = (uintptr_t)cfg;
    if (idx >= 1 && idx <= 4) return (int)(idx - 1);
    return -1;
}

static ilx_egl_ctx_t *ctx_from_handle(EGLContext h)
{
    uintptr_t idx = (uintptr_t)h;
    if (idx >= 0x2000 && idx < 0x2000 + ILX_EGL_MAX_CTX) {
        ilx_egl_ctx_t *c = &g_ctxs[idx - 0x2000];
        if (c->used) return c;
    }
    return NULL;
}

static ilx_egl_surf_t *surf_from_handle(EGLSurface h)
{
    uintptr_t idx = (uintptr_t)h;
    if (idx >= 0x3000 && idx < 0x3000 + ILX_EGL_MAX_SURF) {
        ilx_egl_surf_t *s = &g_surfs[idx - 0x3000];
        if (s->used) return s;
    }
    return NULL;
}

/* ---- Core EGL 1.5 API ---- */
EGLint eglGetError(void)
{
    EGLint e = t_err;
    t_err = EGL_SUCCESS;
    return e;
}

EGLDisplay eglGetDisplay(EGLNativeDisplayType display_id)
{
    (void)display_id;
    ilx_hc_fn hc = ilx_get_hc();
    if (!hc || hc(ILX_HC_MOD_GLES, ILX_HC_GLES_INFO, 0, 0, 0, 0, 0, 0) <= 0)
        return EGL_NO_DISPLAY;
    return ILX_DEFAULT_DPY;
}

EGLDisplay eglGetPlatformDisplay(EGLenum platform, void *native_display, const EGLAttrib *attrib_list)
{
    (void)platform; (void)native_display; (void)attrib_list;
    return eglGetDisplay(EGL_DEFAULT_DISPLAY);
}

EGLDisplay eglGetPlatformDisplayEXT(EGLenum platform, void *native_display, const EGLint *attrib_list)
{
    (void)platform; (void)native_display; (void)attrib_list;
    return eglGetDisplay(EGL_DEFAULT_DISPLAY);
}

EGLBoolean eglInitialize(EGLDisplay dpy, EGLint *major, EGLint *minor)
{
    if (dpy != ILX_DEFAULT_DPY) { t_err = EGL_BAD_DISPLAY; return EGL_FALSE; }
    ilx_hc_fn hc = ilx_get_hc();
    if (!hc || hc(ILX_HC_MOD_GLES, ILX_HC_GLES_INFO, 0, 0, 0, 0, 0, 0) <= 0) {
        t_err = EGL_NOT_INITIALIZED;
        return EGL_FALSE;
    }
    uint32_t vis = 0, depth = 24;
    if (hc(ILX_HC_MOD_GLES, ILX_HC_GLES_X11_INFO,
           (uint64_t)(uintptr_t)&vis, (uint64_t)(uintptr_t)&depth, 0, 0, 0, 0) == 0) {
        g_x11_visual_id = vis;
        if (depth) g_x11_depth = depth;
    }
    g_dpy_inited = 1;
    if (major) *major = 1;
    if (minor) *minor = 5;
    t_err = EGL_SUCCESS;
    return EGL_TRUE;
}

EGLBoolean eglTerminate(EGLDisplay dpy)
{
    if (dpy != ILX_DEFAULT_DPY) { t_err = EGL_BAD_DISPLAY; return EGL_FALSE; }
    g_dpy_inited = 0;
    t_err = EGL_SUCCESS;
    return EGL_TRUE;
}

const char *eglQueryString(EGLDisplay dpy, EGLint name)
{
    if (dpy == EGL_NO_DISPLAY) {
        if (name == EGL_EXTENSIONS) {
            t_err = EGL_SUCCESS;
            return "EGL_EXT_client_extensions EGL_EXT_platform_base "
                   "EGL_EXT_platform_x11 EGL_KHR_platform_x11 "
                   "EGL_EXT_device_base EGL_EXT_device_enumeration EGL_EXT_device_query "
                   "EGL_KHR_client_get_all_proc_addresses EGL_KHR_get_all_proc_addresses";
        }
        if (name == EGL_VERSION) { t_err = EGL_SUCCESS; return "1.5"; }
        t_err = EGL_BAD_DISPLAY;
        return NULL;
    }
    if (dpy != ILX_DEFAULT_DPY) { t_err = EGL_BAD_DISPLAY; return NULL; }
    if (!g_dpy_inited) { t_err = EGL_NOT_INITIALIZED; return NULL; }
    t_err = EGL_SUCCESS;
    switch (name) {
    case EGL_VENDOR:      return "iLinux Native OpenGLES";
    case EGL_VERSION:     return "1.5 iLinux-EAGL";
    case EGL_CLIENT_APIS: return "OpenGL_ES";
    case EGL_EXTENSIONS:
        return "EGL_KHR_create_context EGL_KHR_surfaceless_context "
               "EGL_KHR_get_all_proc_addresses EGL_KHR_config_attribs "
               "EGL_KHR_fence_sync EGL_KHR_wait_sync "
               "EGL_KHR_swap_buffers_with_damage EGL_EXT_swap_buffers_with_damage "
               "EGL_EXT_device_query EGL_MESA_query_driver "
               "EGL_EXT_platform_x11 EGL_KHR_platform_x11";
    default:
        t_err = EGL_BAD_PARAMETER;
        return NULL;
    }
}

EGLBoolean eglGetConfigs(EGLDisplay dpy, EGLConfig *configs, EGLint config_size, EGLint *num_config)
{
    if (dpy != ILX_DEFAULT_DPY) { t_err = EGL_BAD_DISPLAY; return EGL_FALSE; }
    if (!g_dpy_inited) { t_err = EGL_NOT_INITIALIZED; return EGL_FALSE; }
    if (!num_config) { t_err = EGL_BAD_PARAMETER; return EGL_FALSE; }
    if (!configs) {
        *num_config = 4;
        t_err = EGL_SUCCESS;
        return EGL_TRUE;
    }
    EGLint n = config_size < 4 ? config_size : 4;
    if (n < 0) n = 0;
    for (EGLint i = 0; i < n; i++) configs[i] = (EGLConfig)(uintptr_t)(i + 1);
    *num_config = n;
    t_err = EGL_SUCCESS;
    return EGL_TRUE;
}

EGLBoolean eglChooseConfig(EGLDisplay dpy, const EGLint *attrib_list,
                           EGLConfig *configs, EGLint config_size, EGLint *num_config)
{
    if (dpy != ILX_DEFAULT_DPY) { t_err = EGL_BAD_DISPLAY; return EGL_FALSE; }
    if (!g_dpy_inited) { t_err = EGL_NOT_INITIALIZED; return EGL_FALSE; }
    if (!num_config) { t_err = EGL_BAD_PARAMETER; return EGL_FALSE; }

    EGLint req_r = 0, req_g = 0, req_b = 0, req_a = 0, req_d = 0, req_s = 0;
    EGLint req_id = EGL_DONT_CARE, req_samples = 0, req_render = 0;
    if (attrib_list) {
        for (int i = 0; attrib_list[i] != EGL_NONE; i += 2) {
            EGLint k = attrib_list[i], v = attrib_list[i + 1];
            if (v == EGL_DONT_CARE) continue;
            switch (k) {
            case EGL_RED_SIZE:        req_r = v; break;
            case EGL_GREEN_SIZE:      req_g = v; break;
            case EGL_BLUE_SIZE:       req_b = v; break;
            case EGL_ALPHA_SIZE:      req_a = v; break;
            case EGL_DEPTH_SIZE:      req_d = v; break;
            case EGL_STENCIL_SIZE:    req_s = v; break;
            case EGL_CONFIG_ID:       req_id = v; break;
            case EGL_SAMPLES:         req_samples = v; break;
            case EGL_RENDERABLE_TYPE: req_render = v; break;
            default: break;
            }
        }
    }

    EGLint matched = 0;
    const EGLint our_render = EGL_OPENGL_ES_BIT | EGL_OPENGL_ES2_BIT | EGL_OPENGL_ES3_BIT;
    for (int i = 0; i < 4; i++) {
        const ilx_egl_cfg_t *c = &k_cfgs[i];
        if (req_id != EGL_DONT_CARE && c->id != req_id) continue;
        if (c->r < req_r || c->g < req_g || c->b < req_b || c->a < req_a) continue;
        if (c->depth < req_d || c->stencil < req_s) continue;
        if (req_samples > 0) continue;
        if (req_render && (our_render & req_render) != req_render) continue;
        if (configs && matched < config_size)
            configs[matched] = (EGLConfig)(uintptr_t)c->id;
        matched++;
    }
    if (configs && matched > config_size) matched = config_size;
    *num_config = matched;
    t_err = EGL_SUCCESS;
    return EGL_TRUE;
}

EGLBoolean eglGetConfigAttrib(EGLDisplay dpy, EGLConfig config, EGLint attribute, EGLint *value)
{
    if (dpy != ILX_DEFAULT_DPY) { t_err = EGL_BAD_DISPLAY; return EGL_FALSE; }
    if (!g_dpy_inited) { t_err = EGL_NOT_INITIALIZED; return EGL_FALSE; }
    int idx = cfg_from_handle(config);
    if (idx < 0 || !value) { t_err = EGL_BAD_CONFIG; return EGL_FALSE; }
    const ilx_egl_cfg_t *c = &k_cfgs[idx];
    t_err = EGL_SUCCESS;
    switch (attribute) {
    case EGL_CONFIG_ID:              *value = c->id; break;
    case EGL_RED_SIZE:               *value = c->r; break;
    case EGL_GREEN_SIZE:             *value = c->g; break;
    case EGL_BLUE_SIZE:              *value = c->b; break;
    case EGL_ALPHA_SIZE:             *value = c->a; break;
    case EGL_BUFFER_SIZE:            *value = c->r + c->g + c->b + c->a; break;
    case EGL_DEPTH_SIZE:             *value = c->depth; break;
    case EGL_STENCIL_SIZE:           *value = c->stencil; break;
    case EGL_ALPHA_MASK_SIZE:        *value = 0; break;
    case EGL_LUMINANCE_SIZE:         *value = 0; break;
    case EGL_CONFIG_CAVEAT:          *value = EGL_NONE; break;
    case EGL_LEVEL:                  *value = 0; break;
    case EGL_MAX_PBUFFER_WIDTH:      *value = 4096; break;
    case EGL_MAX_PBUFFER_HEIGHT:     *value = 4096; break;
    case EGL_MAX_PBUFFER_PIXELS:     *value = 4096 * 4096; break;
    case EGL_NATIVE_RENDERABLE:      *value = EGL_TRUE; break;
    case EGL_NATIVE_VISUAL_ID:       *value = (EGLint)g_x11_visual_id; break;
    case EGL_NATIVE_VISUAL_TYPE:     *value = 4 /* TrueColor */; break;
    case EGL_SAMPLES:                *value = 0; break;
    case EGL_SAMPLE_BUFFERS:         *value = 0; break;
    case EGL_SURFACE_TYPE:           *value = EGL_WINDOW_BIT | EGL_PBUFFER_BIT | EGL_PIXMAP_BIT; break;
    case EGL_TRANSPARENT_TYPE:       *value = EGL_NONE; break;
    case EGL_TRANSPARENT_RED_VALUE:
    case EGL_TRANSPARENT_GREEN_VALUE:
    case EGL_TRANSPARENT_BLUE_VALUE: *value = 0; break;
    case EGL_BIND_TO_TEXTURE_RGB:    *value = EGL_TRUE; break;
    case EGL_BIND_TO_TEXTURE_RGBA:   *value = EGL_TRUE; break;
    case EGL_MIN_SWAP_INTERVAL:      *value = 0; break;
    case EGL_MAX_SWAP_INTERVAL:      *value = 1; break;
    case EGL_COLOR_BUFFER_TYPE:      *value = EGL_RGB_BUFFER; break;
    case EGL_RENDERABLE_TYPE:
    case EGL_CONFORMANT:
        *value = EGL_OPENGL_ES_BIT | EGL_OPENGL_ES2_BIT | EGL_OPENGL_ES3_BIT;
        break;
    default:
        t_err = EGL_BAD_ATTRIBUTE;
        return EGL_FALSE;
    }
    return EGL_TRUE;
}

static EGLSurface create_surf_common(EGLDisplay dpy, EGLConfig config, int kind,
                                     uint64_t win, uint32_t w, uint32_t h)
{
    if (dpy != ILX_DEFAULT_DPY) { t_err = EGL_BAD_DISPLAY; return EGL_NO_SURFACE; }
    if (!g_dpy_inited) { t_err = EGL_NOT_INITIALIZED; return EGL_NO_SURFACE; }
    int cidx = cfg_from_handle(config);
    if (cidx < 0) { t_err = EGL_BAD_CONFIG; return EGL_NO_SURFACE; }
    ilx_hc_fn hc = ilx_get_hc();
    if (!hc) { t_err = EGL_BAD_ALLOC; return EGL_NO_SURFACE; }

    int slot = -1;
    for (int i = 0; i < ILX_EGL_MAX_SURF; i++) {
        if (!g_surfs[i].used) { slot = i; break; }
    }
    if (slot < 0) { t_err = EGL_BAD_ALLOC; return EGL_NO_SURFACE; }

    int64_t hid = hc(ILX_HC_MOD_GLES, ILX_HC_GLES_CREATE_SURF,
                     (uint64_t)(kind == 1 ? 1 : 0), win, w, h, 0, 0);
    if (hid <= 0) { t_err = EGL_BAD_ALLOC; return EGL_NO_SURFACE; }

    uint32_t qw = w, qh = h;
    (void)hc(ILX_HC_MOD_GLES, ILX_HC_GLES_QUERY_SURF, (uint64_t)hid,
             (uint64_t)(uintptr_t)&qw, (uint64_t)(uintptr_t)&qh, 0, 0, 0);

    g_surfs[slot].used    = 1;
    g_surfs[slot].host_id = (uint32_t)hid;
    g_surfs[slot].cfg_id  = k_cfgs[cidx].id;
    g_surfs[slot].kind    = kind;
    g_surfs[slot].w       = qw ? qw : 64;
    g_surfs[slot].h       = qh ? qh : 64;
    t_err = EGL_SUCCESS;
    return (EGLSurface)(uintptr_t)(0x3000 + slot);
}

EGLSurface eglCreateWindowSurface(EGLDisplay dpy, EGLConfig config,
                                  EGLNativeWindowType win, const EGLint *attrib_list)
{
    (void)attrib_list;
    if (!win) { t_err = EGL_BAD_NATIVE_WINDOW; return EGL_NO_SURFACE; }
    return create_surf_common(dpy, config, 1, (uint64_t)win, 300, 300);
}

EGLSurface eglCreatePlatformWindowSurface(EGLDisplay dpy, EGLConfig config,
                                          void *native_window, const EGLAttrib *attrib_list)
{
    (void)attrib_list;
    if (!native_window) { t_err = EGL_BAD_NATIVE_WINDOW; return EGL_NO_SURFACE; }
    /* On X11 platform, native_window is a pointer to X11 Window (unsigned long / uint32_t). */
    uintptr_t win = *(const uintptr_t *)native_window;
    if (!win) { t_err = EGL_BAD_NATIVE_WINDOW; return EGL_NO_SURFACE; }
    return create_surf_common(dpy, config, 1, (uint64_t)win, 300, 300);
}

EGLSurface eglCreatePlatformWindowSurfaceEXT(EGLDisplay dpy, EGLConfig config,
                                             void *native_window, const EGLint *attrib_list)
{
    (void)attrib_list;
    if (!native_window) { t_err = EGL_BAD_NATIVE_WINDOW; return EGL_NO_SURFACE; }
    uintptr_t win = *(const uintptr_t *)native_window;
    if (!win) { t_err = EGL_BAD_NATIVE_WINDOW; return EGL_NO_SURFACE; }
    return create_surf_common(dpy, config, 1, (uint64_t)win, 300, 300);
}

EGLSurface eglCreatePbufferSurface(EGLDisplay dpy, EGLConfig config, const EGLint *attrib_list)
{
    uint32_t w = 64, h = 64;
    if (attrib_list) {
        for (int i = 0; attrib_list[i] != EGL_NONE; i += 2) {
            if (attrib_list[i] == EGL_WIDTH && attrib_list[i + 1] > 0)
                w = (uint32_t)attrib_list[i + 1];
            else if (attrib_list[i] == EGL_HEIGHT && attrib_list[i + 1] > 0)
                h = (uint32_t)attrib_list[i + 1];
        }
    }
    return create_surf_common(dpy, config, 0, 0, w, h);
}

EGLSurface eglCreatePixmapSurface(EGLDisplay dpy, EGLConfig config,
                                  EGLNativePixmapType pixmap, const EGLint *attrib_list)
{
    (void)pixmap; (void)attrib_list;
    return create_surf_common(dpy, config, 2, 0, 64, 64);
}

EGLSurface eglCreatePlatformPixmapSurface(EGLDisplay dpy, EGLConfig config,
                                          void *native_pixmap, const EGLAttrib *attrib_list)
{
    (void)native_pixmap; (void)attrib_list;
    return create_surf_common(dpy, config, 2, 0, 64, 64);
}

EGLSurface eglCreatePbufferFromClientBuffer(EGLDisplay dpy, EGLenum buftype,
                                            EGLClientBuffer buffer, EGLConfig config,
                                            const EGLint *attrib_list)
{
    (void)buftype; (void)buffer;
    return eglCreatePbufferSurface(dpy, config, attrib_list);
}

EGLBoolean eglDestroySurface(EGLDisplay dpy, EGLSurface surface)
{
    if (dpy != ILX_DEFAULT_DPY) { t_err = EGL_BAD_DISPLAY; return EGL_FALSE; }
    ilx_egl_surf_t *s = surf_from_handle(surface);
    if (!s) { t_err = EGL_BAD_SURFACE; return EGL_FALSE; }
    ilx_hc_fn hc = ilx_get_hc();
    if (hc) (void)hc(ILX_HC_MOD_GLES, ILX_HC_GLES_DESTROY_SURF, s->host_id, 0, 0, 0, 0, 0);
    if (t_cur_draw == surface || t_cur_read == surface) {
        s->pending_destroy = 1;
    } else {
        s->used = 0;
        s->pending_destroy = 0;
        s->host_id = 0;
    }
    t_err = EGL_SUCCESS;
    return EGL_TRUE;
}

EGLBoolean eglQuerySurface(EGLDisplay dpy, EGLSurface surface, EGLint attribute, EGLint *value)
{
    if (dpy != ILX_DEFAULT_DPY) { t_err = EGL_BAD_DISPLAY; return EGL_FALSE; }
    ilx_egl_surf_t *s = surf_from_handle(surface);
    if (!s || !value) { t_err = EGL_BAD_SURFACE; return EGL_FALSE; }
    if (attribute == EGL_WIDTH || attribute == EGL_HEIGHT) {
        ilx_hc_fn hc = ilx_get_hc();
        if (hc) {
            uint32_t qw = s->w, qh = s->h;
            if (hc(ILX_HC_MOD_GLES, ILX_HC_GLES_QUERY_SURF, s->host_id,
                   (uint64_t)(uintptr_t)&qw, (uint64_t)(uintptr_t)&qh, 0, 0, 0) == 0) {
                if (qw) s->w = qw;
                if (qh) s->h = qh;
            }
        }
    }
    t_err = EGL_SUCCESS;
    switch (attribute) {
    case EGL_CONFIG_ID:             *value = s->cfg_id; break;
    case EGL_WIDTH:                 *value = (EGLint)s->w; break;
    case EGL_HEIGHT:                *value = (EGLint)s->h; break;
    case EGL_RENDER_BUFFER:         *value = EGL_BACK_BUFFER; break;
    case EGL_SWAP_BEHAVIOR:         *value = EGL_BUFFER_PRESERVED; break;
    case EGL_LARGEST_PBUFFER:       *value = EGL_FALSE; break;
    case EGL_TEXTURE_FORMAT:        *value = EGL_NONE; break;
    case EGL_TEXTURE_TARGET:        *value = EGL_NONE; break;
    case EGL_MIPMAP_TEXTURE:        *value = EGL_FALSE; break;
    case EGL_MIPMAP_LEVEL:          *value = 0; break;
    case EGL_HORIZONTAL_RESOLUTION:
    case EGL_VERTICAL_RESOLUTION:
    case EGL_PIXEL_ASPECT_RATIO:    *value = 10000; break;
    default:
        t_err = EGL_BAD_ATTRIBUTE;
        return EGL_FALSE;
    }
    return EGL_TRUE;
}

EGLBoolean eglSurfaceAttrib(EGLDisplay dpy, EGLSurface surface, EGLint attribute, EGLint value)
{
    (void)attribute; (void)value;
    if (dpy != ILX_DEFAULT_DPY) { t_err = EGL_BAD_DISPLAY; return EGL_FALSE; }
    if (!surf_from_handle(surface)) { t_err = EGL_BAD_SURFACE; return EGL_FALSE; }
    t_err = EGL_SUCCESS;
    return EGL_TRUE;
}

EGLBoolean eglBindAPI(EGLenum api)
{
    if (api != EGL_OPENGL_ES_API && api != EGL_OPENGL_API) {
        t_err = EGL_BAD_PARAMETER;
        return EGL_FALSE;
    }
    t_api = api;
    t_err = EGL_SUCCESS;
    return EGL_TRUE;
}

EGLenum eglQueryAPI(void)
{
    return t_api;
}

EGLContext eglCreateContext(EGLDisplay dpy, EGLConfig config,
                            EGLContext share_context, const EGLint *attrib_list)
{
    if (dpy != ILX_DEFAULT_DPY) { t_err = EGL_BAD_DISPLAY; return EGL_NO_CONTEXT; }
    if (!g_dpy_inited) { t_err = EGL_NOT_INITIALIZED; return EGL_NO_CONTEXT; }
    int cidx = cfg_from_handle(config);
    if (cidx < 0 && config != NULL) { t_err = EGL_BAD_CONFIG; return EGL_NO_CONTEXT; }

    EGLint major = 2, minor = 0;
    if (attrib_list) {
        for (int i = 0; attrib_list[i] != EGL_NONE; i += 2) {
            if (attrib_list[i] == EGL_CONTEXT_MAJOR_VERSION) major = attrib_list[i + 1];
            else if (attrib_list[i] == EGL_CONTEXT_MINOR_VERSION) minor = attrib_list[i + 1];
        }
    }
    if (major < 2) major = 2;
    if (major > 3) { t_err = EGL_BAD_MATCH; return EGL_NO_CONTEXT; }

    ilx_egl_ctx_t *share = share_context ? ctx_from_handle(share_context) : NULL;
    if (share_context && !share) { t_err = EGL_BAD_CONTEXT; return EGL_NO_CONTEXT; }

    ilx_hc_fn hc = ilx_get_hc();
    if (!hc) { t_err = EGL_BAD_ALLOC; return EGL_NO_CONTEXT; }

    int slot = -1;
    for (int i = 0; i < ILX_EGL_MAX_CTX; i++) {
        if (!g_ctxs[i].used) { slot = i; break; }
    }
    if (slot < 0) { t_err = EGL_BAD_ALLOC; return EGL_NO_CONTEXT; }

    int64_t hid = hc(ILX_HC_MOD_GLES, ILX_HC_GLES_CREATE_CTX,
                     (uint64_t)major, share ? share->host_id : 0, 0, 0, 0, 0);
    if (hid <= 0) { t_err = EGL_BAD_ALLOC; return EGL_NO_CONTEXT; }

    g_ctxs[slot].used    = 1;
    g_ctxs[slot].host_id = (uint32_t)hid;
    g_ctxs[slot].cfg_id  = (cidx >= 0) ? k_cfgs[cidx].id : 1;
    g_ctxs[slot].major   = major;
    g_ctxs[slot].minor   = minor;
    t_err = EGL_SUCCESS;
    return (EGLContext)(uintptr_t)(0x2000 + slot);
}

EGLBoolean eglDestroyContext(EGLDisplay dpy, EGLContext ctx)
{
    if (dpy != ILX_DEFAULT_DPY) { t_err = EGL_BAD_DISPLAY; return EGL_FALSE; }
    ilx_egl_ctx_t *c = ctx_from_handle(ctx);
    if (!c) { t_err = EGL_BAD_CONTEXT; return EGL_FALSE; }
    ilx_hc_fn hc = ilx_get_hc();
    if (hc) (void)hc(ILX_HC_MOD_GLES, ILX_HC_GLES_DESTROY_CTX, c->host_id, 0, 0, 0, 0, 0);
    if (t_cur_ctx == ctx) {
        c->pending_destroy = 1;
    } else {
        c->used = 0;
        c->pending_destroy = 0;
        c->host_id = 0;
    }
    t_err = EGL_SUCCESS;
    return EGL_TRUE;
}

EGLBoolean eglMakeCurrent(EGLDisplay dpy, EGLSurface draw, EGLSurface read, EGLContext ctx)
{
    if (dpy != ILX_DEFAULT_DPY) { t_err = EGL_BAD_DISPLAY; return EGL_FALSE; }
    if (!g_dpy_inited) { t_err = EGL_NOT_INITIALIZED; return EGL_FALSE; }
    ilx_hc_fn hc = ilx_get_hc();
    if (!hc) { t_err = EGL_BAD_ACCESS; return EGL_FALSE; }

    EGLContext prev_ctx_h  = t_cur_ctx;
    EGLSurface prev_draw_h = t_cur_draw;
    EGLSurface prev_read_h = t_cur_read;

    if (ctx == EGL_NO_CONTEXT) {
        (void)hc(ILX_HC_MOD_GLES, ILX_HC_GLES_MAKE_CURRENT, 0, 0, 0, 0, 0, 0);
        t_cur_dpy  = EGL_NO_DISPLAY;
        t_cur_ctx  = EGL_NO_CONTEXT;
        t_cur_draw = EGL_NO_SURFACE;
        t_cur_read = EGL_NO_SURFACE;
        ilx_egl_ctx_t *pc = ctx_from_handle(prev_ctx_h);
        if (pc && pc->pending_destroy) { pc->used = 0; pc->pending_destroy = 0; pc->host_id = 0; }
        ilx_egl_surf_t *pd = surf_from_handle(prev_draw_h);
        if (pd && pd->pending_destroy) { pd->used = 0; pd->pending_destroy = 0; pd->host_id = 0; }
        ilx_egl_surf_t *pr = surf_from_handle(prev_read_h);
        if (pr && pr->pending_destroy) { pr->used = 0; pr->pending_destroy = 0; pr->host_id = 0; }
        t_err = EGL_SUCCESS;
        return EGL_TRUE;
    }

    ilx_egl_ctx_t *c = ctx_from_handle(ctx);
    if (!c) { t_err = EGL_BAD_CONTEXT; return EGL_FALSE; }
    ilx_egl_surf_t *ds = (draw != EGL_NO_SURFACE) ? surf_from_handle(draw) : NULL;
    ilx_egl_surf_t *rs = (read != EGL_NO_SURFACE) ? surf_from_handle(read) : ds;
    if ((draw != EGL_NO_SURFACE && !ds) || (read != EGL_NO_SURFACE && !rs)) {
        t_err = EGL_BAD_SURFACE;
        return EGL_FALSE;
    }

    int64_t r = hc(ILX_HC_MOD_GLES, ILX_HC_GLES_MAKE_CURRENT,
                   c->host_id, ds ? ds->host_id : 0, rs ? rs->host_id : 0, 0, 0, 0);
    if (r < 0) { t_err = EGL_BAD_ACCESS; return EGL_FALSE; }

    t_cur_dpy  = dpy;
    t_cur_ctx  = ctx;
    t_cur_draw = draw;
    t_cur_read = read;
    if (prev_ctx_h != ctx) {
        ilx_egl_ctx_t *pc = ctx_from_handle(prev_ctx_h);
        if (pc && pc->pending_destroy) { pc->used = 0; pc->pending_destroy = 0; pc->host_id = 0; }
    }
    if (prev_draw_h != draw && prev_draw_h != read) {
        ilx_egl_surf_t *pd = surf_from_handle(prev_draw_h);
        if (pd && pd->pending_destroy) { pd->used = 0; pd->pending_destroy = 0; pd->host_id = 0; }
    }
    if (prev_read_h != draw && prev_read_h != read) {
        ilx_egl_surf_t *pr = surf_from_handle(prev_read_h);
        if (pr && pr->pending_destroy) { pr->used = 0; pr->pending_destroy = 0; pr->host_id = 0; }
    }
    t_err = EGL_SUCCESS;
    return EGL_TRUE;
}

EGLContext eglGetCurrentContext(void) { return t_cur_ctx; }
EGLDisplay eglGetCurrentDisplay(void) { return t_cur_dpy; }
EGLSurface eglGetCurrentSurface(EGLint readdraw)
{
    if (readdraw == EGL_DRAW) return t_cur_draw;
    if (readdraw == EGL_READ) return t_cur_read;
    t_err = EGL_BAD_PARAMETER;
    return EGL_NO_SURFACE;
}

EGLBoolean eglQueryContext(EGLDisplay dpy, EGLContext ctx, EGLint attribute, EGLint *value)
{
    if (dpy != ILX_DEFAULT_DPY) { t_err = EGL_BAD_DISPLAY; return EGL_FALSE; }
    ilx_egl_ctx_t *c = ctx_from_handle(ctx);
    if (!c || !value) { t_err = EGL_BAD_CONTEXT; return EGL_FALSE; }
    t_err = EGL_SUCCESS;
    switch (attribute) {
    case EGL_CONFIG_ID:              *value = c->cfg_id; break;
    case EGL_CONTEXT_CLIENT_TYPE:    *value = EGL_OPENGL_ES_API; break;
    case EGL_CONTEXT_CLIENT_VERSION: *value = c->major; break;
    case EGL_RENDER_BUFFER:          *value = EGL_BACK_BUFFER; break;
    default:
        t_err = EGL_BAD_ATTRIBUTE;
        return EGL_FALSE;
    }
    return EGL_TRUE;
}

EGLBoolean eglSwapBuffers(EGLDisplay dpy, EGLSurface surface)
{
    if (dpy != ILX_DEFAULT_DPY) { t_err = EGL_BAD_DISPLAY; return EGL_FALSE; }
    ilx_egl_surf_t *s = surf_from_handle(surface);
    if (!s) { t_err = EGL_BAD_SURFACE; return EGL_FALSE; }
    ilx_hc_fn hc = ilx_get_hc();
    if (!hc) { t_err = EGL_BAD_ACCESS; return EGL_FALSE; }
    int64_t r = hc(ILX_HC_MOD_GLES, ILX_HC_GLES_SWAP_BUFFERS, s->host_id, 0, 0, 0, 0, 0);
    if (r < 0) { t_err = EGL_BAD_CURRENT_SURFACE; return EGL_FALSE; }
    t_err = EGL_SUCCESS;
    return EGL_TRUE;
}

EGLBoolean eglCopyBuffers(EGLDisplay dpy, EGLSurface surface, EGLNativePixmapType target)
{
    (void)target;
    return eglSwapBuffers(dpy, surface);
}

EGLBoolean eglSwapInterval(EGLDisplay dpy, EGLint interval)
{
    (void)interval;
    if (dpy != ILX_DEFAULT_DPY) { t_err = EGL_BAD_DISPLAY; return EGL_FALSE; }
    t_err = EGL_SUCCESS;
    return EGL_TRUE;
}

EGLBoolean eglWaitGL(void)     { t_err = EGL_SUCCESS; return EGL_TRUE; }
EGLBoolean eglWaitNative(EGLint engine) { (void)engine; t_err = EGL_SUCCESS; return EGL_TRUE; }
EGLBoolean eglWaitClient(void) { t_err = EGL_SUCCESS; return EGL_TRUE; }

EGLBoolean eglReleaseThread(void)
{
    if (t_cur_ctx != EGL_NO_CONTEXT)
        (void)eglMakeCurrent(ILX_DEFAULT_DPY, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    t_err = EGL_SUCCESS;
    return EGL_TRUE;
}

EGLBoolean eglBindTexImage(EGLDisplay dpy, EGLSurface surface, EGLint buffer)
{
    (void)dpy; (void)surface; (void)buffer;
    t_err = EGL_SUCCESS;
    return EGL_TRUE;
}

EGLBoolean eglReleaseTexImage(EGLDisplay dpy, EGLSurface surface, EGLint buffer)
{
    (void)dpy; (void)surface; (void)buffer;
    t_err = EGL_SUCCESS;
    return EGL_TRUE;
}

/* ---- Sync & Image Stubs (EGL 1.5 + KHR) ---- */
EGLSync eglCreateSync(EGLDisplay dpy, EGLenum type, const EGLAttrib *attrib_list)
{
    (void)type; (void)attrib_list;
    if (dpy != ILX_DEFAULT_DPY) { t_err = EGL_BAD_DISPLAY; return EGL_NO_SYNC; }
    t_err = EGL_SUCCESS;
    return (EGLSync)(uintptr_t)(0x4000u + (g_sync_seq++ & 0xFFFFu));
}

EGLBoolean eglDestroySync(EGLDisplay dpy, EGLSync sync)
{
    (void)sync;
    if (dpy != ILX_DEFAULT_DPY) { t_err = EGL_BAD_DISPLAY; return EGL_FALSE; }
    t_err = EGL_SUCCESS;
    return EGL_TRUE;
}

EGLint eglClientWaitSync(EGLDisplay dpy, EGLSync sync, EGLint flags, EGLTime timeout)
{
    (void)dpy; (void)sync; (void)flags; (void)timeout;
    t_err = EGL_SUCCESS;
    return EGL_CONDITION_SATISFIED;
}

EGLBoolean eglWaitSync(EGLDisplay dpy, EGLSync sync, EGLint flags)
{
    (void)dpy; (void)sync; (void)flags;
    t_err = EGL_SUCCESS;
    return EGL_TRUE;
}

EGLBoolean eglGetSyncAttrib(EGLDisplay dpy, EGLSync sync, EGLint attribute, EGLAttrib *value)
{
    (void)dpy; (void)sync;
    if (!value) { t_err = EGL_BAD_PARAMETER; return EGL_FALSE; }
    if (attribute == EGL_SYNC_TYPE)           *value = EGL_SYNC_FENCE;
    else if (attribute == EGL_SYNC_STATUS)    *value = EGL_SIGNALED;
    else if (attribute == EGL_SYNC_CONDITION) *value = EGL_SYNC_PRIOR_COMMANDS_COMPLETE;
    else { t_err = EGL_BAD_ATTRIBUTE; return EGL_FALSE; }
    t_err = EGL_SUCCESS;
    return EGL_TRUE;
}

EGLImage eglCreateImage(EGLDisplay dpy, EGLContext ctx, EGLenum target,
                        EGLClientBuffer buffer, const EGLAttrib *attrib_list)
{
    (void)dpy; (void)ctx; (void)target; (void)buffer; (void)attrib_list;
    t_err = EGL_BAD_ALLOC;
    return EGL_NO_IMAGE;
}

EGLBoolean eglDestroyImage(EGLDisplay dpy, EGLImage image)
{
    (void)dpy; (void)image;
    t_err = EGL_SUCCESS;
    return EGL_TRUE;
}

EGLImage eglCreateImageKHR(EGLDisplay dpy, EGLContext ctx, EGLenum target,
                           EGLClientBuffer buffer, const EGLint *attrib_list)
{
    (void)attrib_list;
    return eglCreateImage(dpy, ctx, target, buffer, NULL);
}

EGLBoolean eglDestroyImageKHR(EGLDisplay dpy, EGLImage image)
{
    return eglDestroyImage(dpy, image);
}

EGLBoolean eglSwapBuffersWithDamageKHR(EGLDisplay dpy, EGLSurface surface,
                                       const EGLint *rects, EGLint n_rects)
{
    (void)rects; (void)n_rects;
    return eglSwapBuffers(dpy, surface);
}

EGLBoolean eglSwapBuffersWithDamageEXT(EGLDisplay dpy, EGLSurface surface,
                                       const EGLint *rects, EGLint n_rects)
{
    (void)rects; (void)n_rects;
    return eglSwapBuffers(dpy, surface);
}

EGLBoolean eglSetDamageRegionKHR(EGLDisplay dpy, EGLSurface surface,
                                 EGLint *rects, EGLint n_rects)
{
    (void)dpy; (void)surface; (void)rects; (void)n_rects;
    t_err = EGL_SUCCESS;
    return EGL_TRUE;
}

/* ---- EGL_EXT_device_query / EGL_EXT_device_enumeration / EGL_MESA_query_driver ---- */
#define ILX_EGL_DEFAULT_DEV ((void *)(uintptr_t)0x5001)
#define EGL_DEVICE_EXT      0x322C

EGLBoolean eglQueryDisplayAttribEXT(EGLDisplay dpy, EGLint attribute, EGLAttrib *value)
{
    if (dpy != ILX_DEFAULT_DPY) { t_err = EGL_BAD_DISPLAY; return EGL_FALSE; }
    if (!value) { t_err = EGL_BAD_PARAMETER; return EGL_FALSE; }
    if (attribute == EGL_DEVICE_EXT) {
        *value = (EGLAttrib)(uintptr_t)ILX_EGL_DEFAULT_DEV;
        t_err = EGL_SUCCESS;
        return EGL_TRUE;
    }
    t_err = EGL_BAD_ATTRIBUTE;
    return EGL_FALSE;
}

EGLBoolean eglQueryDeviceAttribEXT(void *device, EGLint attribute, EGLAttrib *value)
{
    (void)device; (void)attribute; (void)value;
    t_err = EGL_BAD_ATTRIBUTE;
    return EGL_FALSE;
}

const char *eglQueryDeviceStringEXT(void *device, EGLint name)
{
    if (device != ILX_EGL_DEFAULT_DEV) { t_err = EGL_BAD_PARAMETER; return NULL; }
    if (name == EGL_EXTENSIONS) {
        t_err = EGL_SUCCESS;
        return "";
    }
    t_err = EGL_BAD_PARAMETER;
    return NULL;
}

EGLBoolean eglQueryDevicesEXT(EGLint max_devices, void **devices, EGLint *num_devices)
{
    if (!num_devices) { t_err = EGL_BAD_PARAMETER; return EGL_FALSE; }
    if (!devices || max_devices <= 0) {
        *num_devices = 1;
        t_err = EGL_SUCCESS;
        return EGL_TRUE;
    }
    devices[0] = ILX_EGL_DEFAULT_DEV;
    *num_devices = 1;
    t_err = EGL_SUCCESS;
    return EGL_TRUE;
}

const char *eglGetDisplayDriverName(EGLDisplay dpy)
{
    if (dpy != ILX_DEFAULT_DPY) { t_err = EGL_BAD_DISPLAY; return NULL; }
    t_err = EGL_SUCCESS;
    return "apple-gles";
}

/* ---- eglGetProcAddress (EGL_KHR_get_all_proc_addresses + GLES host procs) ---- */
typedef struct {
    const char *name;
    __eglMustCastToProperFunctionPointerType fn;
} ilx_egl_proc_t;

__eglMustCastToProperFunctionPointerType eglGetProcAddress(const char *procname)
{
    if (!procname || !procname[0]) return NULL;

    static const ilx_egl_proc_t k_egl_procs[] = {
        { "eglBindAPI",                         (__eglMustCastToProperFunctionPointerType)eglBindAPI },
        { "eglBindTexImage",                    (__eglMustCastToProperFunctionPointerType)eglBindTexImage },
        { "eglChooseConfig",                    (__eglMustCastToProperFunctionPointerType)eglChooseConfig },
        { "eglClientWaitSync",                  (__eglMustCastToProperFunctionPointerType)eglClientWaitSync },
        { "eglClientWaitSyncKHR",               (__eglMustCastToProperFunctionPointerType)eglClientWaitSync },
        { "eglCopyBuffers",                     (__eglMustCastToProperFunctionPointerType)eglCopyBuffers },
        { "eglCreateContext",                   (__eglMustCastToProperFunctionPointerType)eglCreateContext },
        { "eglCreateImage",                     (__eglMustCastToProperFunctionPointerType)eglCreateImage },
        { "eglCreateImageKHR",                  (__eglMustCastToProperFunctionPointerType)eglCreateImageKHR },
        { "eglCreatePbufferFromClientBuffer",   (__eglMustCastToProperFunctionPointerType)eglCreatePbufferFromClientBuffer },
        { "eglCreatePbufferSurface",            (__eglMustCastToProperFunctionPointerType)eglCreatePbufferSurface },
        { "eglCreatePixmapSurface",             (__eglMustCastToProperFunctionPointerType)eglCreatePixmapSurface },
        { "eglCreatePlatformPixmapSurface",     (__eglMustCastToProperFunctionPointerType)eglCreatePlatformPixmapSurface },
        { "eglCreatePlatformWindowSurface",     (__eglMustCastToProperFunctionPointerType)eglCreatePlatformWindowSurface },
        { "eglCreatePlatformWindowSurfaceEXT",  (__eglMustCastToProperFunctionPointerType)eglCreatePlatformWindowSurfaceEXT },
        { "eglCreateSync",                      (__eglMustCastToProperFunctionPointerType)eglCreateSync },
        { "eglCreateSyncKHR",                   (__eglMustCastToProperFunctionPointerType)eglCreateSync },
        { "eglCreateWindowSurface",             (__eglMustCastToProperFunctionPointerType)eglCreateWindowSurface },
        { "eglDestroyContext",                  (__eglMustCastToProperFunctionPointerType)eglDestroyContext },
        { "eglDestroyImage",                    (__eglMustCastToProperFunctionPointerType)eglDestroyImage },
        { "eglDestroyImageKHR",                 (__eglMustCastToProperFunctionPointerType)eglDestroyImageKHR },
        { "eglDestroySurface",                  (__eglMustCastToProperFunctionPointerType)eglDestroySurface },
        { "eglDestroySync",                     (__eglMustCastToProperFunctionPointerType)eglDestroySync },
        { "eglDestroySyncKHR",                  (__eglMustCastToProperFunctionPointerType)eglDestroySync },
        { "eglGetConfigAttrib",                 (__eglMustCastToProperFunctionPointerType)eglGetConfigAttrib },
        { "eglGetConfigs",                      (__eglMustCastToProperFunctionPointerType)eglGetConfigs },
        { "eglGetCurrentContext",               (__eglMustCastToProperFunctionPointerType)eglGetCurrentContext },
        { "eglGetCurrentDisplay",               (__eglMustCastToProperFunctionPointerType)eglGetCurrentDisplay },
        { "eglGetCurrentSurface",               (__eglMustCastToProperFunctionPointerType)eglGetCurrentSurface },
        { "eglGetDisplay",                      (__eglMustCastToProperFunctionPointerType)eglGetDisplay },
        { "eglGetDisplayDriverName",            (__eglMustCastToProperFunctionPointerType)eglGetDisplayDriverName },
        { "eglGetError",                        (__eglMustCastToProperFunctionPointerType)eglGetError },
        { "eglGetPlatformDisplay",              (__eglMustCastToProperFunctionPointerType)eglGetPlatformDisplay },
        { "eglGetPlatformDisplayEXT",           (__eglMustCastToProperFunctionPointerType)eglGetPlatformDisplayEXT },
        { "eglGetProcAddress",                  (__eglMustCastToProperFunctionPointerType)eglGetProcAddress },
        { "eglGetSyncAttrib",                   (__eglMustCastToProperFunctionPointerType)eglGetSyncAttrib },
        { "eglGetSyncAttribKHR",                (__eglMustCastToProperFunctionPointerType)eglGetSyncAttrib },
        { "eglInitialize",                      (__eglMustCastToProperFunctionPointerType)eglInitialize },
        { "eglMakeCurrent",                     (__eglMustCastToProperFunctionPointerType)eglMakeCurrent },
        { "eglQueryAPI",                        (__eglMustCastToProperFunctionPointerType)eglQueryAPI },
        { "eglQueryContext",                    (__eglMustCastToProperFunctionPointerType)eglQueryContext },
        { "eglQueryDeviceAttribEXT",            (__eglMustCastToProperFunctionPointerType)eglQueryDeviceAttribEXT },
        { "eglQueryDeviceStringEXT",            (__eglMustCastToProperFunctionPointerType)eglQueryDeviceStringEXT },
        { "eglQueryDevicesEXT",                 (__eglMustCastToProperFunctionPointerType)eglQueryDevicesEXT },
        { "eglQueryDisplayAttribEXT",           (__eglMustCastToProperFunctionPointerType)eglQueryDisplayAttribEXT },
        { "eglQueryString",                     (__eglMustCastToProperFunctionPointerType)eglQueryString },
        { "eglQuerySurface",                    (__eglMustCastToProperFunctionPointerType)eglQuerySurface },
        { "eglReleaseTexImage",                 (__eglMustCastToProperFunctionPointerType)eglReleaseTexImage },
        { "eglReleaseThread",                   (__eglMustCastToProperFunctionPointerType)eglReleaseThread },
        { "eglSetDamageRegionKHR",              (__eglMustCastToProperFunctionPointerType)eglSetDamageRegionKHR },
        { "eglSurfaceAttrib",                   (__eglMustCastToProperFunctionPointerType)eglSurfaceAttrib },
        { "eglSwapBuffers",                     (__eglMustCastToProperFunctionPointerType)eglSwapBuffers },
        { "eglSwapBuffersWithDamageEXT",        (__eglMustCastToProperFunctionPointerType)eglSwapBuffersWithDamageEXT },
        { "eglSwapBuffersWithDamageKHR",        (__eglMustCastToProperFunctionPointerType)eglSwapBuffersWithDamageKHR },
        { "eglSwapInterval",                    (__eglMustCastToProperFunctionPointerType)eglSwapInterval },
        { "eglTerminate",                       (__eglMustCastToProperFunctionPointerType)eglTerminate },
        { "eglWaitClient",                      (__eglMustCastToProperFunctionPointerType)eglWaitClient },
        { "eglWaitGL",                          (__eglMustCastToProperFunctionPointerType)eglWaitGL },
        { "eglWaitNative",                      (__eglMustCastToProperFunctionPointerType)eglWaitNative },
        { "eglWaitSync",                        (__eglMustCastToProperFunctionPointerType)eglWaitSync },
        { "eglWaitSyncKHR",                     (__eglMustCastToProperFunctionPointerType)eglWaitSync },
    };
    if (procname[0] == 'e' && procname[1] == 'g' && procname[2] == 'l') {
        for (size_t i = 0; i < sizeof(k_egl_procs) / sizeof(k_egl_procs[0]); i++) {
            if (ilx_streq(procname, k_egl_procs[i].name))
                return k_egl_procs[i].fn;
        }
        return NULL;
    }

    /* Forward gl* proc lookups straight to host mod_gles -> ARM64 thunk! */
    if (procname[0] == 'g' && procname[1] == 'l') {
        ilx_hc_fn hc = ilx_get_hc();
        if (!hc) return NULL;
        int64_t fn = hc(ILX_HC_MOD_GLES, ILX_HC_GLES_GET_PROC,
                        (uint64_t)(uintptr_t)procname, 0, 0, 0, 0, 0);
        return fn > 0 ? (__eglMustCastToProperFunctionPointerType)(uintptr_t)fn : NULL;
    }
    return NULL;
}

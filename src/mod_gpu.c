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
#include <string.h>
#include <stdio.h>
#include <mach/mach_time.h>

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

    /* Optional probe for MoltenVK (Vulkan-over-Metal) in standard Homebrew/system paths. */
    static const char *const mvk_paths[] = {
        "/opt/homebrew/lib/libMoltenVK.dylib",
        "/usr/local/lib/libMoltenVK.dylib",
        "libMoltenVK.dylib",
    };
    for (size_t i = 0; i < sizeof mvk_paths / sizeof mvk_paths[0]; i++) {
        void *hm = dlopen(mvk_paths[i], RTLD_LAZY);
        if (hm) { g_has_moltenvk = 1; dlclose(hm); break; }
    }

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

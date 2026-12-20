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
#include <stdlib.h>
#include <mach-o/dyld.h>
#include <mach/mach_time.h>
#include <pthread.h>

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
#define ILX_VK_STUB_MAX 1024
void *ilx_vk_targets[ILX_VK_STUB_MAX];
extern unsigned char ilx_vk_stub_base[];
static int g_vk_ntargets;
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

static void *vk_wrap_fn(void *host_fn)
{
    if (!host_fn) return NULL;
    pthread_mutex_lock(&g_vk_lock);
    for (int i = 0; i < g_vk_ntargets; i++) {
        if (ilx_vk_targets[i] == host_fn) {
            pthread_mutex_unlock(&g_vk_lock);
            return &ilx_vk_stub_base[(size_t)i * 8];
        }
    }
    if (g_vk_ntargets >= ILX_VK_STUB_MAX) {
        pthread_mutex_unlock(&g_vk_lock);
        return NULL;
    }
    int slot = g_vk_ntargets++;
    ilx_vk_targets[slot] = host_fn;
    pthread_mutex_unlock(&g_vk_lock);
    return &ilx_vk_stub_base[(size_t)slot * 8];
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

/* Host-side wrappers that strip guest pAllocator callbacks (NULL is spec-legal). */
static int32_t host_vkCreateInstance(const void *ci, const void *alloc, void *out)
{
    (void)alloc;
    if (!p_vk_create_inst) return -3; /* VK_ERROR_INITIALIZATION_FAILED */
    int32_t rc = p_vk_create_inst(ci, NULL, out);
    if (rc == 0 && out && *(void **)out) {
        void *inst = *(void **)out;
        if (!p_vk_destroy_inst) p_vk_destroy_inst = (fn_vk_destroy_inst)p_vk_gipa(inst, "vkDestroyInstance");
        if (!p_vk_create_dev)   p_vk_create_dev   = (fn_vk_create_dev)p_vk_gipa(inst, "vkCreateDevice");
        if (!p_vk_gdpa)         p_vk_gdpa         = (fn_vk_gdpa)p_vk_gipa(inst, "vkGetDeviceProcAddr");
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
    if (rc == 0 && out && *(void **)out && p_vk_gdpa && !p_vk_destroy_dev)
        p_vk_destroy_dev = (fn_vk_destroy_dev)p_vk_gdpa(*(void **)out, "vkDestroyDevice");
    return rc;
}
static void host_vkDestroyDevice(void *dev, const void *alloc)
{
    (void)alloc;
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
    if (strcmp(name, "vkCreateInstance") == 0)
        return vk_wrap_fn((void *)host_vkCreateInstance);
    if (strcmp(name, "vkDestroyInstance") == 0)
        return vk_wrap_fn((void *)host_vkDestroyInstance);
    if (strcmp(name, "vkCreateDevice") == 0)
        return vk_wrap_fn((void *)host_vkCreateDevice);
    if (strcmp(name, "vkDestroyDevice") == 0)
        return vk_wrap_fn((void *)host_vkDestroyDevice);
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
